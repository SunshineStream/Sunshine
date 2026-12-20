/**
 * @file src/process.h
 * @brief Declarations for the startup and shutdown of the apps started by a streaming Session.
 */
#pragma once

#ifndef __kernel_entry
  /**
   * @def __kernel_entry
   * @brief Macro for kernel entry.
   */
  #define __kernel_entry
#endif

// standard includes
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>

// local includes
#include "config.h"
#include "logging.h"
#include "platform/common.h"
#include "rtsp.h"
#include "src/compat/boost_process.h"
#include "utility.h"

/**
 * @def DEFAULT_APP_IMAGE_PATH
 * @brief Macro for DEFAULT APP IMAGE PATH.
 */
#define DEFAULT_APP_IMAGE_PATH SUNSHINE_ASSETS_DIR "/box.png"

namespace proc {
  /**
   * @brief Maximum time session teardown waits for the process lifecycle mutex.
   */
  inline constexpr std::chrono::seconds PROC_LIFECYCLE_LOCK_TIMEOUT {2};

  /**
   * @brief Boost.Process pipe stream used for child-process I/O.
   */
  using file_t = util::safe_ptr_v2<FILE, int, &fclose>;

  /**
   * @brief Parsed command arguments used when launching a child process.
   */
  using cmd_t = config::prep_cmd_t;

  /**
   * pre_cmds -- guaranteed to be executed unless any of the commands fail.
   * detached -- commands detached from Sunshine
   * cmd -- Runs indefinitely until:
   *    No session is running and a different set of commands it to be executed
   *    Command exits
   * working_dir -- the process working directory. This is required for some games to run properly.
   * cmd_output --
   *    empty    -- The output of the commands are appended to the output of sunshine
   *    "null"   -- The output of the commands are discarded
   *    filename -- The output of the commands are appended to filename
   */
  struct ctx_t {
    std::vector<cmd_t> prep_cmds;  ///< Prep cmds.

    /**
     * Some applications, such as Steam, either exit quickly, or keep running indefinitely.
     *
     * Apps that launch normal child processes and terminate will be handled by the process
     * grouping logic (wait_all). However, apps that launch child processes indirectly or
     * into another process group (such as UWP apps) can only be handled by the auto-detach
     * heuristic which catches processes that exit 0 very quickly, but we won't have proper
     * process tracking for those.
     *
     * For cases where users just want to kick off a background process and never manage the
     * lifetime of that process, they can use detached commands for that.
     */
    std::vector<std::string> detached;

    std::string name;  ///< Human-readable name for this item.
    std::string cmd;  ///< Command line used to launch the application.
    std::string working_dir;  ///< Working dir.
    std::string output;  ///< Captured output from the launched process.
    std::string image_path;  ///< Image path.
    std::string id;  ///< Stable identifier for the configured application.
    bool elevated;  ///< Whether the process should be launched elevated.
    bool auto_detach;  ///< Whether the process should detach automatically.
    bool wait_all;  ///< Whether Sunshine waits for all child processes.
    std::chrono::seconds exit_timeout;  ///< Exit timeout.
    bool input_only = false;  ///< Synthetic app that streams no captured video while keeping input and audio active.
  };

  /**
   * @brief Tracks launched child processes and terminates them during shutdown.
   */
  class proc_t {
  public:
    /**
     * @brief Default constructor for the generated type.
     */
    proc_t() = default;

    /**
     * @brief Move-construct a process manager.
     *
     * The lifecycle mutex is deliberately not moved: the destination starts with an
     * uncontended mutex because a moved-from mutex may still be held by another thread.
     *
     * @param other Process manager to move state from.
     */
    proc_t(proc_t &&other) noexcept;

    /**
     * @brief Move-assign a process manager.
     *
     * This instance keeps its own lifecycle mutex for the same reason as the move
     * constructor.
     *
     * @param other Process manager to move state from.
     * @return Reference to this instance.
     */
    proc_t &operator=(proc_t &&other) noexcept;

    /**
     * @brief Construct a process manager.
     *
     * @param env Environment used when launching processes.
     * @param apps Application launch contexts.
     */
    proc_t(
      boost::process::v1::environment &&env,
      std::vector<ctx_t> &&apps
    ):
        _app_id(0),
        _env(std::move(env)),
        _apps(std::move(apps)) {
    }

    /**
     * @brief Launch the configured application process.
     *
     * @param app_id App ID.
     * @param launch_session Launch session.
     * @return Process exit code or launch error status.
     */
    int execute(int app_id, std::shared_ptr<rtsp_stream::launch_session_t> launch_session);

    /**
     * @return `_app_id` if a process is running, otherwise returns `0`
     */
    int running();

    /**
     * @brief Check whether a process launch is currently being prepared.
     *
     * This stays true from the start of execute() until it returns, including while prep
     * commands are running before the launched process exists.
     *
     * @return true while execute() is in progress.
     */
    bool launch_in_progress() const {
      return _launch_in_progress.load(std::memory_order_acquire);
    }

    /**
     * @brief Check whether the running app is the synthetic "Input Only" placeholder.
     *
     * Unlike the configured app ID, this stays valid for the lifetime of the session even if
     * `input.enable_input_only_mode` is turned off while the placeholder is still running.
     *
     * @return true if an input-only session is currently running.
     */
    bool is_input_only_running() const;

    /**
     * @brief Get the launch instance serial of the running input-only placeholder.
     *
     * A session stores this serial at start so its teardown can verify the placeholder it
     * was started over has not been replaced by a launched app in the meantime.
     *
     * @return The current launch serial while the input-only placeholder is running, otherwise 0.
     */
    std::uint64_t input_only_instance();

    /**
     * @brief Terminate the input-only placeholder if it is still the running instance.
     *
     * The instance check, the running placeholder recheck, and the termination happen
     * under the lifecycle mutex, so a concurrent app replacement via `execute()` can neither
     * interleave nor be terminated by this teardown.
     *
     * @param instance Placeholder launch serial observed by the session when it started.
     * @param still_unused Called under the lifecycle mutex; returning false keeps the placeholder.
     * @return true when the placeholder instance was still current and got terminated.
     */
    bool terminate_input_only_instance(std::uint64_t instance, const std::function<bool()> &still_unused);

    /**
     * @brief Terminate the current input-only placeholder instance using a test seam.
     *
     * Tests use the hook to model a launch racing the teardown: the hook runs under the
     * lifecycle mutex after the checks passed, so a replacement `execute()` started from it
     * must block until this call finishes.
     *
     * @param instance Placeholder launch serial observed by the session when it started.
     * @param still_unused Called under the lifecycle mutex; returning false keeps the placeholder.
     * @param after_checks_hook Called under the lifecycle mutex after the checks passed and
     *        before the placeholder is terminated.
     * @return true when the placeholder instance was still current and got terminated.
     */
    template<typename Hook>
    bool terminate_input_only_instance(std::uint64_t instance, const std::function<bool()> &still_unused, const Hook &after_checks_hook) {
      if (instance == 0) {
        return false;
      }

      std::unique_lock lock {_proc_lifecycle_mutex, std::defer_lock};
      if (!lock.try_lock_for(PROC_LIFECYCLE_LOCK_TIMEOUT)) {
        BOOST_LOG(debug) << "Skipping input-only placeholder teardown: process lifecycle lock is busy";
        return false;
      }

      if (instance != _launch_serial || !is_input_only_running()) {
        return false;
      }
      if (!still_unused()) {
        return false;
      }

      after_checks_hook();
      terminate_locked();
      return true;
    }

    /**
     * @brief Reinstall the Input Only placeholder after a tracked real app exited.
     *
     * Used when Input Only sessions outlive the tracked app: the placeholder is installed
     * as a placebo without running prep commands and without a launch session, so those
     * clients keep streaming and `/resume` keeps reporting the input-only app. Nothing
     * may be installed when this is called, and no process is terminated.
     *
     * @return The new launch serial of the restored placeholder, or 0 when it cannot be restored.
     */
    std::uint64_t restore_input_only_placeholder();

    ~proc_t();

    /**
     * @brief Return the configured applications.
     *
     * @return Immutable application list owned by the process manager.
     */
    const std::vector<ctx_t> &get_apps() const;
    /**
     * @brief Return the configured applications.
     *
     * @return Mutable application list owned by the process manager.
     */
    std::vector<ctx_t> &get_apps();
    /**
     * @brief Get app image.
     *
     * @param app_id App ID.
     * @return Validated image path for the requested application.
     */
    std::string get_app_image(int app_id);
    /**
     * @brief Get last run app name.
     *
     * @return Name of the most recently launched application.
     */
    std::string get_last_run_app_name();
    /**
     * @brief Terminate the launched application process.
     *
     * Takes the lifecycle mutex for the whole cleanup, so it serializes with `execute()`
     * and placeholder teardown via `terminate_input_only_instance()`.
     */
    void terminate();

    /**
     * @brief Update the cached app list and environment without disturbing running process state.
     *
     * This replaces only the application configuration data (_apps and _env) from a newly parsed
     * proc_t, preserving the current _app_id, _process, _process_group, and other fields that
     * track an in-flight streaming session.
     *
     * @param other The newly parsed proc_t whose apps and env will be moved into this instance.
     */
    void update_apps_and_env(proc_t &&other);

#ifdef SUNSHINE_TESTS
    /**
     * @brief Get the current process environment (strictly for unit tests).
     */
    const boost::process::v1::environment &get_env() const {
      return _env;
    }
#endif

  private:
    /**
     * @brief Terminate the launched application process. The lifecycle mutex must be held.
     *
     * Only call this while holding `_proc_lifecycle_mutex`; use the public `terminate()`
     * from everywhere else.
     */
    void terminate_locked();

    std::timed_mutex _proc_lifecycle_mutex;  ///< Serializes app replacement against placeholder teardown.
    std::uint64_t _launch_serial {};  ///< Serial incremented by every execute() to identify the launched instance.
    std::atomic_bool _launch_in_progress {};  ///< True while execute() is preparing a launch.

    int _app_id;

    boost::process::v1::environment _env;
    std::vector<ctx_t> _apps;
    ctx_t _app;
    std::chrono::steady_clock::time_point _app_launch_time;

    // If no command associated with _app_id, yet it's still running
    bool placebo {};

    boost::process::v1::child _process;
    boost::process::v1::group _process_group;

    file_t _pipe;
    std::vector<cmd_t>::const_iterator _app_prep_it;
    std::vector<cmd_t>::const_iterator _app_prep_begin;
  };

  /**
   * @brief Decide whether terminating a process must also destroy virtual gamepads.
   *
   * An Input Only placeholder being replaced by a real app keeps the gamepads of its
   * connected Input Only clients; a tracked real app exiting keeps gamepads while any
   * Input Only session is still running.
   *
   * @param terminating_input_only Whether the terminated app is the Input Only placeholder.
   * @param running_sessions Number of streaming sessions still running.
   * @param running_input_only_sessions Number of Input Only streaming sessions still running.
   * @return True when virtual gamepads must be terminated.
   */
  bool should_terminate_gamepads(bool terminating_input_only, std::uint32_t running_sessions, std::uint32_t running_input_only_sessions);

  /**
   * @brief Calculate a stable id based on name and image data
   * @return Tuple of id calculated without index (for use if no collision) and one with.
   *
   * @param app_name App name.
   * @param app_image_path App image path.
   * @param index Zero-based index of the item being addressed.
   */
  std::tuple<std::string, std::string> calculate_app_id(const std::string &app_name, std::string app_image_path, int index);

  /**
   * @brief Prepare a configured command for execution.
   *
   * @param command Configured command line.
   * @return Command line with any package-specific launcher prefix applied.
   */
  std::string prepare_command(const std::string &command);

  bool check_valid_png(const std::filesystem::path &path);
  /**
   * @brief Validate app image path.
   *
   * @param app_image_path Candidate image path from the application configuration.
   * @return Existing PNG path, or the default application image when validation fails.
   */
  std::string validate_app_image_path(std::string app_image_path);
  /**
   * @brief Refresh cached platform state from the operating system.
   *
   * @param file_name File name.
   */
  void refresh(const std::string &file_name);
  /**
   * @brief Parse serialized text into the corresponding runtime representation.
   *
   * @param file_name File name.
   * @return Parsed value or parse status.
   */
  std::optional<proc::proc_t> parse(const std::string &file_name);

  /**
   * @brief Initialize proc functions
   * @return Unique pointer to `deinit_t` to manage cleanup
   */
  std::unique_ptr<platf::deinit_t> init();

  /**
   * @brief Terminates all child processes in a process group.
   * @param child_process The child process itself.
   * @param group The group of all children in the process tree.
   * @param exit_timeout The timeout to wait for the process group to gracefully exit.
   */
  void terminate_process_group(boost::process::v1::child &child_process, boost::process::v1::group &group, std::chrono::seconds exit_timeout);

  extern proc_t proc;

  /**
   * @brief Get a consistent copy of the synthetic "Input Only" application ID.
   *
   * @return The ID string, or an empty string when input-only mode is disabled.
   */
  std::string
    get_input_only_app_id();

  /**
   * @brief Set the synthetic "Input Only" application ID.
   *
   * @param id The new application ID; an empty string clears the cached ID.
   */
  void
    set_input_only_app_id(std::string id);
}  // namespace proc
