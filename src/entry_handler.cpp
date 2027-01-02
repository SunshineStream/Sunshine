/**
 * @file entry_handler.cpp
 * @brief Definitions for entry handling functions.
 */
// standard includes
#include <array>
#include <csignal>
#include <format>
#include <iostream>
#include <thread>

// local includes
#include "config.h"
#include "confighttp.h"
#include "entry_handler.h"
#include "globals.h"
#include "httpcommon.h"
#include "logging.h"
#include "network.h"
#include "platform/common.h"
#ifdef _WIN32
  #include "compat/boost_process.h"
  #include "platform/windows/service_startup.h"
  #include "platform/windows/utf_utils.h"

  #include <shellapi.h>
  #include <shlobj.h>
#endif

extern "C" {
#ifdef _WIN32
  #include <iphlpapi.h>
#endif
}

using namespace std::literals;

std::string get_launch_ui_url(const std::optional<std::string> &path) {
  std::string url = std::format("https://{}:{}", net::get_bind_address_url_host(), static_cast<int>(net::map_port(confighttp::PORT_HTTPS)));
  if (path) {
    url += *path;
  }
  return url;
}

void launch_ui(const std::optional<std::string> &path) {
  platf::open_url(get_launch_ui_url(path));
}

namespace args {
  int creds(const char *name, int argc, char *argv[]) {
    if (argc < 2 || argv[0] == "help"sv || argv[1] == "help"sv) {
      return help(name);
    }

    http::save_user_creds(config::sunshine.credentials_file, argv[0], argv[1]);

    return 0;
  }

  int help(const char *name) {
    logging::print_help(name);
    return 0;
  }

  int version() {
    // version was already logged at startup
    return 0;
  }

#ifdef _WIN32
  int restore_nvprefs_undo() {
    if (nvprefs_instance.load()) {
      nvprefs_instance.restore_from_and_delete_undo_file_if_exists();
      nvprefs_instance.unload();
    }
    return 0;
  }
#endif
}  // namespace args

namespace lifetime {
  char **argv;  ///< Command-line argument vector.
  std::atomic_int desired_exit_code;  ///< Desired exit code.

  void exit_sunshine(int exit_code, bool async) {
    // Store the exit code of the first exit_sunshine() call
    int zero = 0;
    desired_exit_code.compare_exchange_strong(zero, exit_code);

    // Raise SIGINT to start termination
    std::raise(SIGINT);

    // Termination will happen asynchronously, but the caller may
    // have wanted synchronous behavior.
    while (!async) {
      std::this_thread::sleep_for(1s);
    }
  }

  void debug_trap() {
#ifdef _WIN32
    DebugBreak();
#else
    std::raise(SIGTRAP);
#endif
  }

  char **get_argv() {
    return argv;
  }
}  // namespace lifetime

void log_publisher_data() {
  BOOST_LOG(info) << "Package Publisher: "sv << SUNSHINE_PUBLISHER_NAME;
  BOOST_LOG(info) << "Publisher Website: "sv << SUNSHINE_PUBLISHER_WEBSITE;
  BOOST_LOG(info) << "Get support: "sv << SUNSHINE_PUBLISHER_ISSUE_URL;
}

#ifdef _WIN32
bool is_gamestream_enabled() {
  DWORD enabled;
  DWORD size = sizeof(enabled);
  return RegGetValueW(
           HKEY_LOCAL_MACHINE,
           L"SOFTWARE\\NVIDIA Corporation\\NvStream",
           L"EnableStreaming",
           RRF_RT_REG_DWORD,
           nullptr,
           &enabled,
           &size
         ) == ERROR_SUCCESS &&
         enabled != 0;
}

namespace service_ctrl {
  /**
   * @brief Restrict the local preference to a signed-in user at the active console.
   * @return False for SYSTEM, non-interactive processes, session changes or lookup failures.
   */
  static bool at_user_console() {
    DWORD session = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session) || !session || session != WTSGetActiveConsoleSessionId()) {
      return false;
    }

    alignas(SID) std::array<BYTE, SECURITY_MAX_SID_SIZE> sid {};
    for (const auto kind : {WinLocalSystemSid, WinInteractiveSid}) {
      DWORD size = sid.size();
      BOOL member = FALSE;
      if (!CreateWellKnownSid(kind, nullptr, sid.data(), &size) || !CheckTokenMembership(nullptr, sid.data(), &member)) {
        return false;
      }
      if ((kind == WinInteractiveSid) != (member != FALSE)) {
        return false;
      }
    }
    return true;
  }

  /**
   * @brief Owns Windows service-manager handles for the Sunshine service.
   */
  class service_controller {
  public:
    /**
     * @brief Explicitly open the Windows service manager and Sunshine service handle.
     *
     * @param service_desired_access SERVICE_* desired access flags.
     */
    explicit service_controller(DWORD service_desired_access) {
      scm_handle = OpenSCManagerA(nullptr, nullptr, SC_MANAGER_CONNECT);
      if (!scm_handle) {
        open_error = GetLastError();
        BOOST_LOG(error) << "OpenSCManager() failed: "sv << open_error;
        return;
      }

      service_handle = OpenServiceA(scm_handle, "SunshineService", service_desired_access);
      if (!service_handle) {
        open_error = GetLastError();
        BOOST_LOG(error) << "OpenService() failed: "sv << open_error;
        return;
      }
    }

    ~service_controller() {
      if (service_handle) {
        CloseServiceHandle(service_handle);
      }

      if (scm_handle) {
        CloseServiceHandle(scm_handle);
      }
    }

    /**
     * @brief Asynchronously starts the Sunshine service.
     *
     * @return True when the Windows service API call succeeds.
     */
    bool start_service() {
      if (!service_handle) {
        return false;
      }

      if (!StartServiceA(service_handle, 0, nullptr)) {
        auto winerr = GetLastError();
        if (winerr != ERROR_SERVICE_ALREADY_RUNNING) {
          BOOST_LOG(error) << "StartService() failed: "sv << winerr;
          return false;
        }
      }

      return true;
    }

    /**
     * @brief Query the service status.
     * @param status The SERVICE_STATUS struct to populate.
     *
     * @return True when the Windows service API call succeeds.
     */
    bool query_service_status(SERVICE_STATUS &status) {
      if (!service_handle) {
        return false;
      }

      if (!QueryServiceStatus(service_handle, &status)) {
        auto winerr = GetLastError();
        BOOST_LOG(error) << "QueryServiceStatus() failed: "sv << winerr;
        return false;
      }

      return true;
    }

    /**
     * @brief Read the start type and independent delayed startup preference.
     * @return Current startup settings or the Windows error.
     */
    std::expected<startup_config_t, DWORD> read_startup() const {
      if (!service_handle) {
        return std::unexpected(open_error);
      }
      // QueryServiceConfig documents an 8 KiB maximum, including trailing strings.
      alignas(QUERY_SERVICE_CONFIGW) std::array<BYTE, 8192> buffer {};
      auto *config = reinterpret_cast<QUERY_SERVICE_CONFIGW *>(buffer.data());
      DWORD needed = 0;
      SERVICE_DELAYED_AUTO_START_INFO delay {};
      if (!QueryServiceConfigW(service_handle, config, buffer.size(), &needed) || !QueryServiceConfig2W(service_handle, SERVICE_CONFIG_DELAYED_AUTO_START_INFO, reinterpret_cast<BYTE *>(&delay), sizeof(delay), &needed)) {
        return std::unexpected(GetLastError());
      }
      return startup_config_t {config->dwStartType, delay.fDelayedAutostart != FALSE};
    }

    /**
     * @brief Request write access only after local confirmation and leave the running service alone.
     * @param type Confirmed automatic or manual start type.
     * @return Success or the Windows error.
     */
    std::expected<void, DWORD> set_start_type(DWORD type) const {
      if (!at_user_console()) {
        return std::unexpected(ERROR_ACCESS_DENIED);
      }
      service_controller writer {SERVICE_CHANGE_CONFIG};
      if (!writer.service_handle) {
        // Offer UAC only if Windows refused the write handle. Never retry a change after a failed readback.
        return std::unexpected(writer.open_error == ERROR_ACCESS_DENIED ? DWORD {ERROR_ELEVATION_REQUIRED} : writer.open_error);
      }
      if (!ChangeServiceConfigW(writer.service_handle, SERVICE_NO_CHANGE, type, SERVICE_NO_CHANGE, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr)) {
        return std::unexpected(GetLastError());
      }
      return {};
    }

  private:
    DWORD open_error = ERROR_SUCCESS;  ///< Error from opening the manager or service.
    SC_HANDLE scm_handle = nullptr;
    SC_HANDLE service_handle = nullptr;
  };

  std::string_view startup_status() {
    const service_controller reader {SERVICE_QUERY_CONFIG};
    return startup_key(reader.read_startup());
  }

  bool open_startup_dialog() {
    // The installed host can run as SYSTEM. Never configure a service in the tray process.
    std::array<wchar_t, 32768> executable {};
    const auto length = GetModuleFileNameW(nullptr, executable.data(), executable.size());
    if (length && length < executable.size()) {
      const auto command = std::format(R"("{}" --service-startup)", utf_utils::to_utf8(executable.data()));
      std::error_code ec;
      auto child = platf::run_command(command, {}, platf::command_environment(), nullptr, ec);
      if (!ec && child.valid()) {
        child.detach();
        return true;
      }
    }
    return false;
  }

  /**
   * @brief Offer a new, locally confirmed dialog under Windows administrator approval.
   * @return True if the user declined, canceled UAC or opened the administrative dialog.
   */
  static bool offer_admin_dialog() {
    if (!at_user_console() || IsUserAnAdmin()) {
      return false;
    }
    if (MessageBoxW(nullptr, L"Windows requires administrator permission to change startup. Open the Sunshine startup dialog as administrator?", L"Sunshine - Start with Windows", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES) {
      return true;
    }

    // Only the interactive helper reaches this point. Pass no paths or options from the Web UI.
    std::array<wchar_t, 32768> executable {};
    const auto length = GetModuleFileNameW(nullptr, executable.data(), executable.size());
    if (!length || length >= executable.size() || !at_user_console()) {
      return false;
    }
    SHELLEXECUTEINFOW request {};
    request.cbSize = sizeof(request);
    request.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    request.lpVerb = L"runas";
    request.lpFile = executable.data();
    request.lpParameters = L"--service-startup";
    request.nShow = SW_HIDE;
    return ShellExecuteExW(&request) || GetLastError() == ERROR_CANCELLED;
  }

  /**
   * @brief Explain why startup could not be changed or verified.
   * @param error Error from service access or verification.
   * @return Local guidance without suggesting a successful change.
   */
  static std::wstring startup_error(DWORD error) {
    switch (error) {
      case ERROR_SERVICE_DOES_NOT_EXIST:
        return L"Start with Windows requires an installed copy of Sunshine Service.";
      case ERROR_SERVICE_DISABLED:
        return L"Sunshine Service is disabled. Open services.msc to change its startup type.";
      case ERROR_ELEVATION_REQUIRED:
      case ERROR_ACCESS_DENIED:
        return L"Windows denied access. An administrator can change the startup type of Sunshine Service in services.msc.";
      default:
        return std::format(L"Could not verify the startup setting (Windows error {}). Open Sunshine Service in services.msc to check it.", error);
    }
  }

  int startup_dialog() {
    if (!at_user_console()) {
      return 1;
    }
    constexpr auto title = L"Sunshine - Start with Windows";
    service_controller reader {SERVICE_QUERY_CONFIG};
    const auto result = edit_startup(reader, [&](startup_config_t current, startup_config_t target) {
      const auto prompt = std::format(
        L"Change Sunshine Service from {} to {}?\n\nThis affects all users at the next boot. Your current session will keep running.",
        startup_label(current),
        startup_label(target)
      );
      return MessageBoxW(nullptr, prompt.c_str(), title, MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) == IDYES;
    });
    if (!result) {
      if (result.error() == ERROR_ELEVATION_REQUIRED && offer_admin_dialog()) {
        return 0;
      }
      MessageBoxW(nullptr, startup_error(result.error()).c_str(), title, MB_OK | MB_ICONWARNING);
      return 1;
    }
    if (*result != startup_result::cancelled) {
      MessageBoxW(nullptr, L"The selected startup setting is in effect for the next boot.", title, MB_OK | MB_ICONINFORMATION);
    }
    return 0;
  }

  bool is_service_running() {
    service_controller sc {SERVICE_QUERY_STATUS};

    SERVICE_STATUS status;
    if (!sc.query_service_status(status)) {
      return false;
    }

    return status.dwCurrentState == SERVICE_RUNNING;
  }

  bool start_service() {
    service_controller sc {SERVICE_QUERY_STATUS | SERVICE_START};

    std::cout << "Starting Sunshine..."sv;

    // This operation is asynchronous, so we must wait for it to complete
    if (!sc.start_service()) {
      return false;
    }

    SERVICE_STATUS status;
    do {
      Sleep(1000);
      std::cout << '.';
    } while (sc.query_service_status(status) && status.dwCurrentState == SERVICE_START_PENDING);

    if (status.dwCurrentState != SERVICE_RUNNING) {
      BOOST_LOG(error) << std::format("{} failed to start: {}"sv, platf::SERVICE_NAME, status.dwWin32ExitCode);
      return false;
    }

    std::cout << std::endl;
    return true;
  }

  bool wait_for_ui_ready() {
    std::cout << "Waiting for Web UI to be ready...";

    // Wait up to 30 seconds for the web UI to start
    for (int i = 0; i < 30; i++) {
      PMIB_TCPTABLE tcp_table = nullptr;
      ULONG table_size = 0;
      ULONG err;

      auto fg = util::fail_guard([&tcp_table]() {
        free(tcp_table);
      });

      do {
        // Query all open TCP sockets to look for our web UI port
        err = GetTcpTable(tcp_table, &table_size, false);
        if (err == ERROR_INSUFFICIENT_BUFFER) {
          free(tcp_table);
          tcp_table = (PMIB_TCPTABLE) malloc(table_size);
        }
      } while (err == ERROR_INSUFFICIENT_BUFFER);

      if (err != NO_ERROR) {
        BOOST_LOG(error) << "Failed to query TCP table: "sv << err;
        return false;
      }

      uint16_t port_nbo = htons(net::map_port(confighttp::PORT_HTTPS));
      for (DWORD entry_index = 0; entry_index < tcp_table->dwNumEntries; entry_index++) {
        auto &entry = tcp_table->table[entry_index];

        // Look for our port in the listening state
        if (entry.dwLocalPort == port_nbo && entry.dwState == MIB_TCP_STATE_LISTEN) {
          std::cout << std::endl;
          return true;
        }
      }

      Sleep(1000);
      std::cout << '.';
    }

    std::cout << "timed out"sv << std::endl;
    return false;
  }
}  // namespace service_ctrl
#endif
