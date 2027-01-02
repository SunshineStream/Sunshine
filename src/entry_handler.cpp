/**
 * @file entry_handler.cpp
 * @brief Definitions for entry handling functions.
 */
// standard includes
#include <csignal>
#include <exception>
#include <format>
#include <future>
#include <iostream>
#include <mutex>
#include <thread>
#include <utility>

// local includes
#include "config.h"
#include "confighttp.h"
#include "entry_handler.h"
#include "globals.h"
#include "httpcommon.h"
#include "logging.h"
#include "network.h"
#include "platform/common.h"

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

  namespace {
    /**
     * @brief The cleanup that force_shutdown() runs, and the mutex that guards it.
     */
    struct forced_shutdown_cleanup_t {
      std::mutex mutex;  ///< Guards cleanup.
      std::function<void()> cleanup;  ///< Cleanup run by force_shutdown().
    };

    /**
     * @brief Get the forced-shutdown cleanup state.
     * @return The process-wide forced-shutdown cleanup state.
     */
    forced_shutdown_cleanup_t &forced_shutdown_cleanup() {
      static forced_shutdown_cleanup_t state;
      return state;
    }
  }  // namespace

  void set_forced_shutdown_cleanup(std::function<void()> cleanup) {
    auto &state = forced_shutdown_cleanup();
    std::scoped_lock lock {state.mutex};
    state.cleanup = std::move(cleanup);
  }

  // Catches everything: any failure here must still let the forced shutdown go ahead.
  bool run_forced_shutdown_cleanup(std::chrono::milliseconds timeout) try {
    std::function<void()> cleanup;
    {
      auto &state = forced_shutdown_cleanup();
      std::scoped_lock lock {state.mutex};
      cleanup = state.cleanup;
    }
    if (!cleanup) {
      return true;
    }

    // The packaged task hands an exception from the cleanup back through the future.
    std::packaged_task<void()> task {std::move(cleanup)};
    auto done = task.get_future();
    // Detached, not joined: joining would make the forced shutdown wait on a cleanup that hangs.
    std::thread worker {std::move(task)};  // NOSONAR(cpp:S6168): see above
    worker.detach();  // NOSONAR(cpp:S5962): see above

    if (done.wait_for(timeout) != std::future_status::ready) {
      BOOST_LOG(error) << "Forced-shutdown cleanup didn't finish in "sv << timeout.count() << " ms"sv;
      return false;
    }
    done.get();
    return true;
  } catch (const std::exception &err) {  // NOSONAR(cpp:S1181): see above
    BOOST_LOG(error) << "Forced-shutdown cleanup failed: "sv << err.what();
    return false;
  } catch (...) {  // NOSONAR(cpp:S2738): see above
    BOOST_LOG(error) << "Forced-shutdown cleanup failed with an unknown error"sv;
    return false;
  }

  void force_shutdown() {
    run_forced_shutdown_cleanup();
    logging::log_flush();
    debug_trap();
  }

  void retire_forced_shutdown_cleanup(thread_pool_util::ThreadPool &pool) {
    if (pool.running()) {
      pool.stop();
      pool.join();
    }
    set_forced_shutdown_cleanup({});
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
     * @param service_desired_access SERVICE_* desired access flags.
     */
    explicit service_controller(DWORD service_desired_access) {
      scm_handle = OpenSCManagerA(nullptr, nullptr, SC_MANAGER_CONNECT);
      if (!scm_handle) {
        auto winerr = GetLastError();
        BOOST_LOG(error) << "OpenSCManager() failed: "sv << winerr;
        return;
      }

      service_handle = OpenServiceA(scm_handle, "SunshineService", service_desired_access);
      if (!service_handle) {
        auto winerr = GetLastError();
        BOOST_LOG(error) << "OpenService() failed: "sv << winerr;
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

  private:
    SC_HANDLE scm_handle = nullptr;
    SC_HANDLE service_handle = nullptr;
  };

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
