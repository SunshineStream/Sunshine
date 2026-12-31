/**
 * @file entry_handler.cpp
 * @brief Definitions for entry handling functions.
 */
// standard includes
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
  #include "platform/windows/service_control.h"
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
   * @brief Owns Windows service-manager handles for the Sunshine service.
   */
  class service_controller {
  public:
    /**
     * @brief Explicitly open the Windows service manager and Sunshine service handle.
     *
     * @param calls Service operations for this launch.
     * @param service_desired_access SERVICE_* desired access flags.
     */
    service_controller(const service_api_t &calls, DWORD service_desired_access):
        api {calls} {
      scm_handle = api.open_manager(nullptr, nullptr, SC_MANAGER_CONNECT);
      if (!scm_handle) {
        open_error = GetLastError();
        BOOST_LOG(error) << "OpenSCManager() failed: "sv << open_error;
        return;
      }

      service_handle = api.open_service(scm_handle, "SunshineService", service_desired_access);
      if (!service_handle) {
        open_error = GetLastError();
        BOOST_LOG(error) << "OpenService() failed: "sv << open_error;
        return;
      }
    }

    ~service_controller() {
      if (service_handle) {
        api.close_handle(service_handle);
      }

      if (scm_handle) {
        api.close_handle(scm_handle);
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

      if (!api.start(service_handle, 0, nullptr)) {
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
     * @return ERROR_SUCCESS or the Win32 error from opening or querying the service.
     */
    DWORD query_service_status(SERVICE_STATUS &status) {
      if (!service_handle) {
        return open_error;
      }

      if (!api.query(service_handle, &status)) {
        auto winerr = GetLastError();
        BOOST_LOG(error) << "QueryServiceStatus() failed: "sv << winerr;
        return winerr;
      }

      return ERROR_SUCCESS;
    }

  private:
    const service_api_t &api;  ///< Operations used to open and close these handles.
    SC_HANDLE scm_handle = nullptr;
    SC_HANDLE service_handle = nullptr;
    DWORD open_error = ERROR_SUCCESS;  ///< Preserve the error across logging and cleanup.
  };

  shortcut_action_e shortcut_action_for_status(std::uint32_t query_error, std::uint32_t state) {
    using enum shortcut_action_e;

    if (query_error == ERROR_SERVICE_DOES_NOT_EXIST) {
      return report_missing;
    }
    // A standard user may be unable to query a service that an administrator can start.
    return query_error == ERROR_SUCCESS && state == SERVICE_RUNNING ? done : start;
  }

  shortcut_action_e get_shortcut_action() {
    return service_api_t {}.get_shortcut_action();
  }

  shortcut_action_e service_api_t::get_shortcut_action() const {
    service_controller sc {*this, SERVICE_QUERY_STATUS};
    SERVICE_STATUS status {};
    const auto result = sc.query_service_status(status);
    return shortcut_action_for_status(result, status.dwCurrentState);
  }

  bool start_service() {
    return service_api_t {}.start_service();
  }

  bool service_api_t::start_service() const {
    service_controller sc {*this, SERVICE_QUERY_STATUS | SERVICE_START};

    std::cout << "Starting Sunshine..."sv;

    // This operation is asynchronous, so we must wait for it to complete
    if (!sc.start_service()) {
      return false;
    }

    SERVICE_STATUS status {};
    do {
      wait(1000);
      std::cout << '.';
      if (sc.query_service_status(status) != ERROR_SUCCESS) {
        return false;
      }
    } while (status.dwCurrentState == SERVICE_START_PENDING);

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
