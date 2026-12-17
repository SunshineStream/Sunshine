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
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <thread>
#include <unordered_map>
#include <vector>

// local includes
#include "config.h"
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
   * working_dir -- the working dir. This is required for some games to run properly.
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
  };

  /**
   * @brief Parsed application catalog: app list plus base environment.
   *
   * Published behind `std::shared_ptr<const catalog_t>` so config reloads swap
   * one immutable snapshot for another. Readers hold the shared pointer and
   * never race a reload; session-specific `SUNSHINE_APP_*`/`SUNSHINE_CLIENT_*`
   * variables live only on the launched session, never in the catalog.
   */
  struct catalog_t {
    std::vector<ctx_t> apps;  ///< Configured applications.
    boost::process::v1::environment base_env;  ///< Base environment from apps.json.

    /**
     * @brief Default-construct an empty catalog.
     */
    catalog_t() = default;

    /**
     * @brief Build a catalog from parsed configuration data.
     *
     * @param apps Parsed application list to publish.
     * @param base_env Parsed base environment to publish.
     */
    catalog_t(std::vector<ctx_t> &&apps, boost::process::v1::environment &&base_env) noexcept:
        apps {std::move(apps)},
        base_env {std::move(base_env)} {
    }

    /**
     * @brief Move-construct a catalog snapshot.
     */
    catalog_t(catalog_t &&) noexcept = default;

    /**
     * @brief Move-assign a catalog snapshot.
     *
     * @return Reference to this catalog.
     */
    catalog_t &operator=(catalog_t &&) noexcept = default;

    /**
     * @brief Copy-construct a catalog snapshot.
     */
    catalog_t(const catalog_t &) = default;

    /**
     * @brief Copy-assign a catalog snapshot.
     *
     * @return Reference to this catalog.
     */
    catalog_t &operator=(const catalog_t &) = default;
  };

  /**
   * @brief Tracks launched child processes and terminates them during shutdown.
   *
   * One session at a time owns `_active`, exclusively under `_transition_mutex`.
   * Status queries (`running()`) only read the last published status under the
   * leaf status mutex, so they never touch the transition gate at all.
   */
  class proc_t {
  public:
    /**
     * @brief Construct an idle process manager with an empty catalog.
     */
    proc_t();

    proc_t(const proc_t &) = delete;
    proc_t(proc_t &&) = delete;
    proc_t &operator=(const proc_t &) = delete;
    proc_t &operator=(proc_t &&) = delete;

    /**
     * @brief Launch lifecycle phase published for status queries.
     */
    enum class phase_e {
      idle,  ///< No session active.
      launching,  ///< Session built, child not yet published.
      running,  ///< Session active (or placebo Desktop session).
      terminating,  ///< Session claimed, teardown in progress.
    };

    /**
     * @brief Immutable status snapshot for non-blocking status queries.
     */
    struct status_snapshot_t {
      phase_e phase = phase_e::idle;  ///< Current lifecycle phase.
      int app_id = 0;  ///< Active app id, or 0 when idle/terminating.
      std::string last_app_name;  ///< Name of the most recently launched app.
    };

    /**
     * @brief One owned launch session; moved as a unit, never partially shared.
     */
    struct active_session_t {
      int app_id {};  ///< Launched app id.
      ctx_t app;  ///< Copy of the launched app context.
      boost::process::v1::environment env;  ///< Session environment (base plus session keys).
      file_t pipe;  ///< Log pipe opened before prep commands run.
      boost::process::v1::child process;  ///< Launched root process.
      boost::process::v1::group process_group;  ///< Launched process group.
      std::chrono::steady_clock::time_point launch_time {};  ///< Time the session was published.
      std::size_t prep_completed {};  ///< Leading prep commands completed, undone in reverse.
      bool placebo {};  ///< Desktop session with no root process to track.

      /**
       * @brief Default-construct an empty session.
       */
      active_session_t() = default;

      /**
       * @brief Move-construct a session, transferring ownership of the launch.
       */
      active_session_t(active_session_t &&) noexcept = default;

      /**
       * @brief Move-assign a session, transferring ownership of the launch.
       *
       * @return Reference to this session.
       */
      active_session_t &operator=(active_session_t &&) noexcept = default;
    };

    /**
     * @brief Launch the configured application process.
     *
     * Holds the transition mutex for the whole launch, so the previous
     * session's teardown (including display revert) always completes first.
     *
     * @param app_id App ID.
     * @param launch_session Launch session.
     * @return Process exit code or launch error status.
     */
    int execute(int app_id, std::shared_ptr<rtsp_stream::launch_session_t> launch_session);

    /**
     * @brief Report the currently running app without ever blocking.
     *
     * Reads only the last published status under the leaf status mutex, so
     * the call is O(1) and never waits on the transition gate, prep/undo
     * command waits, or teardown. Natural exits surface on the next watcher
     * poll.
     *
     * @return `_app_id` if an app is running or launching; otherwise `0`.
     */
    int running();

    /**
     * @brief Terminate the launched application process.
     *
     * Holds the transition mutex, so the teardown (including display revert)
     * fully orders against concurrent launches and polls.
     *
     * @param force_revert_display Revert the host display even when no session is active.
     */
    void terminate(bool force_revert_display = false);

    /**
     * @brief Stop the background watcher and tear down any active session.
     *
     * Never holds the transition mutex while joining the watcher thread, so
     * an in-flight watcher teardown can always finish. Called by the process
     * subsystem deinitializer during shutdown.
     */
    void shutdown();

    ~proc_t();

    /**
     * @brief Return a copy of the configured applications.
     *
     * Reads the immutable catalog snapshot, so the copy never races a config
     * reload and never requires holding a lock while iterating.
     *
     * @return Copy of the application list from the active catalog.
     */
    std::vector<ctx_t> get_apps() const;

    /**
     * @brief Return the active application catalog.
     *
     * The shared pointer stays valid after the call, so callers iterate the
     * snapshot without racing a config reload.
     *
     * @return Active immutable catalog.
     */
    std::shared_ptr<const catalog_t> catalog() const;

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
     * @brief Replace the active catalog with freshly parsed configuration.
     *
     * In-flight sessions keep their own environment copy, so a reload can
     * never disturb a running launch or teardown.
     *
     * @param catalog Replacement catalog to publish.
     */
    void update_catalog(catalog_t catalog);

#ifdef SUNSHINE_TESTS
    /**
     * @brief Override the watcher poll interval (strictly for unit tests).
     *
     * @param interval Poll interval; zero restores the production default.
     */
    void set_watcher_interval_for_tests(std::chrono::milliseconds interval) {
      _watcher_interval_override_ms.store(interval.count());
    }
#endif

  private:
    /**
     * @brief Publish a status snapshot for non-blocking queries.
     *
     * The caller must hold the transition mutex.
     *
     * @param status Snapshot to publish.
     */
    void publish_locked(status_snapshot_t status);

    /**
     * @brief Terminate the active session, if any, under the transition mutex.
     *
     * @param force_revert_display Revert the host display even when no session is active.
     */
    void terminate_locked(bool force_revert_display);

    /**
     * @brief Tear down one claimed session: gamepads, process group, undo commands, display revert.
     *
     * Runs under the transition mutex, never under the status or catalog
     * mutexes. Undo commands use the session's own environment and log pipe;
     * launch failures skip the wait and continue with the next undo.
     *
     * @param session Claimed session to tear down.
     * @param revert_display Revert the host display when the session ran an app.
     */
    void teardown_session(active_session_t &&session, bool revert_display);

    /**
     * @brief Start the background watcher thread on first launch.
     *
     * The caller must hold the transition mutex. Never started in the
     * constructor, so static construction cannot deadlock on a loader lock.
     */
    void ensure_watcher_locked();

    /**
     * @brief Background watcher: detect natural exits and reap zombies.
     *
     * @param stop Stop token owned by the watcher thread.
     */
    void watcher_main(std::stop_token stop);

    /**
     * @brief Poll one active session for natural exit; tear down when reaped.
     *
     * The caller must hold the transition mutex. The root process is queried
     * before any blanket `waitpid(-1)` reap, so its exit status is never
     * stolen from under `wait_all` group tracking.
     */
    void poll_active_locked();

    /**
     * @brief Watcher poll interval for the current session state.
     *
     * The caller must hold the transition mutex.
     *
     * @return Active-session poll interval, or the slower placebo interval.
     */
    std::chrono::milliseconds watcher_interval_locked() const;

    mutable std::mutex _transition_mutex;  ///< Serializes complete launch and cleanup transitions.
    mutable std::mutex _catalog_mutex;  ///< Leaf guard for the published catalog pointer.
    std::shared_ptr<const catalog_t> _catalog {std::make_shared<catalog_t>()};  ///< Active immutable configuration snapshot.
    mutable std::mutex _status_mutex;  ///< Leaf guard for the published status snapshot.
    status_snapshot_t _status;  ///< Last published lifecycle status.
    std::optional<active_session_t> _active;  ///< Owned session, exclusively under the transition mutex.
    std::condition_variable _watcher_cv;  ///< Wakes the watcher on session changes and shutdown.
    bool _stopping = false;  ///< Shutdown requested; guarded by the transition mutex.
    std::atomic<long long> _watcher_interval_override_ms {0};  ///< Test-only poll interval override.
    std::jthread _watcher;  ///< Background exit watcher, declared last so it stops first on destruction.
  };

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
   * @param command Command line with any package-specific launcher prefix applied.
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
   * @return Parsed catalog or parse status.
   */
  std::optional<proc::catalog_t> parse_catalog(const std::string &file_name);

  /**
   * @brief Initialize proc functions
   * @return Unique pointer to `deinit_t` to manage cleanup
   */
  std::unique_ptr<platf::deinit_t> init();

  /**
   * @brief Terminates all child processes in a process group.
   * @param child_process The child process itself.
   * @param group The group of all children in the tree.
   * @param exit_timeout The timeout to wait for the process group to gracefully exit.
   */
  void terminate_process_group(boost::process::v1::child &child_process, boost::process::v1::group &group, std::chrono::seconds exit_timeout);

  extern proc_t proc;
}  // namespace proc
