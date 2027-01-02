/**
 * @file tests/unit/platform/windows/test_misc.cpp
 * @brief Tests for Windows thread priority mapping and thread desktops.
 */

// test includes
#include "../../../tests_common.h"

#ifdef _WIN32
  // standard includes
  #include <array>
  #include <format>
  #include <memory>
  #include <stdexcept>
  #include <string>
  #include <thread>
  #include <utility>

  // lib includes
  #include <display_device/settings_manager_interface.h>

  // platform includes
  #include <Windows.h>

  // local includes
  #include <src/display_device.h>
  #include <src/platform/common.h>
  #include <src/platform/windows/misc.h>
  #include <src/utility.h>

namespace {
  /**
   * @brief Get the name of a desktop.
   *
   * @param desktop Desktop handle.
   * @return The desktop name, or an empty string if the handle isn't an open desktop.
   */
  std::wstring desktop_name(HDESK desktop) {
    std::array<wchar_t, 256> name {};
    if (!GetUserObjectInformationW(desktop, UOI_NAME, name.data(), sizeof(name), nullptr)) {
      return {};
    }
    return name.data();
  }

  /**
   * @brief Get the desktop of the calling thread.
   *
   * @return The thread desktop.
   */
  HDESK current_desktop() {
    return GetThreadDesktop(GetCurrentThreadId());
  }

  /**
   * @brief Create a window, which keeps the calling thread on its current desktop until it is destroyed.
   *
   * @return The new message-only window.
   */
  HWND create_window() {
    return CreateWindowExW(0, L"STATIC", nullptr, 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
  }

  /**
   * @brief Run a function on a new thread, which has no windows that would keep it on its desktop.
   *
   * @param function Function to run.
   */
  template<class F>
  void run_on_new_thread(F &&function) {
    std::thread {std::forward<F>(function)}.join();
  }

  /**
   * @brief Desktop created for a test.
   */
  struct test_desktop_t {
    platf::desktop_t desktop;  ///< Owning handle, moved into the code under test.
    HDESK handle = nullptr;  ///< Handle value, kept after the owning handle is moved.
    std::wstring name;  ///< Unique desktop name.

    /**
     * @brief Check whether the handle is still open.
     *
     * Comparing the name keeps a handle value Windows has reused for another object from counting as open.
     *
     * @return `true` if the handle still refers to this desktop.
     */
    bool is_open() const {
      return desktop_name(handle) == name;
    }
  };

  /**
   * @brief Desktops the display device callbacks ran on.
   */
  struct callback_desktops_t {
    std::wstring enumerated_on;  ///< Desktop used to enumerate devices.
    std::wstring mapped_on;  ///< Desktop used to map an output name.
    std::wstring applied_on;  ///< Desktop used to apply settings.
    std::wstring reverted_on;  ///< Desktop used to revert settings.
  };

  /**
   * @brief Settings manager that records the callback desktops without changing any display settings.
   */
  class desktop_recording_manager_t: public display_device::SettingsManagerInterface {
  public:
    /**
     * @brief Record the callback desktops in the given struct.
     *
     * @param recorded Struct to record the desktops in.
     */
    explicit desktop_recording_manager_t(callback_desktops_t &recorded):
        desktops {&recorded} {
    }

    /**
     * @brief Record the desktop and list one device.
     */
    [[nodiscard]] display_device::EnumeratedDeviceList enumAvailableDevices() const override {
      desktops->enumerated_on = desktop_name(current_desktop());
      return {{.m_device_id = "panel", .m_friendly_name = "Panel"}};
    }

    /**
     * @brief Record the desktop and map the device ID to itself.
     */
    [[nodiscard]] std::string getDisplayName(const std::string &id) const override {
      desktops->mapped_on = desktop_name(current_desktop());
      return id;
    }

    /**
     * @brief Record the desktop and report success.
     */
    [[nodiscard]] ApplyResult applySettings(const display_device::SingleDisplayConfiguration &) override {
      desktops->applied_on = desktop_name(current_desktop());
      return ApplyResult::Ok;
    }

    /**
     * @brief Record the desktop and report success.
     */
    [[nodiscard]] RevertResult revertSettings() override {
      desktops->reverted_on = desktop_name(current_desktop());
      return RevertResult::Ok;
    }

    /**
     * @brief Report success.
     */
    [[nodiscard]] bool resetPersistence() override {
      return true;
    }

  private:
    callback_desktops_t *desktops;  ///< Struct the desktops are recorded in.
  };
}  // namespace

/**
 * @brief Thread desktop tests with two private desktops, skipped if the window station doesn't allow creating them.
 */
class WindowsThreadDesktopTest: public BaseTest {  // NOSONAR(cpp:S3656): TEST_F generates subclasses that access the shared fixture state.
protected:
  /**
   * @brief Create the test desktops.
   */
  void SetUp() override {
    BaseTest::SetUp();
    static int counter = 0;
    for (auto *desktop : {&first, &second}) {
      desktop->name = std::format(L"sunshine-test-{}-{}", GetCurrentProcessId(), counter++);
      desktop->desktop.reset(CreateDesktopW(desktop->name.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr));
      if (!desktop->desktop) {
        GTEST_SKIP() << "Can't create a desktop [0x" << util::hex(GetLastError()).to_string_view() << ']';
      }
      desktop->handle = desktop->desktop.get();
    }
  }

  test_desktop_t first;  ///< First test desktop.
  test_desktop_t second;  ///< Second test desktop.
};

TEST(WindowsThreadPriorityTest, MapsEveryPriorityAndIgnoresUnknownValues) {
  using enum platf::thread_priority_e;
  const auto thread = GetCurrentThread();
  const auto original_priority = GetThreadPriority(thread);
  ASSERT_NE(original_priority, THREAD_PRIORITY_ERROR_RETURN);
  const auto restore_priority = util::fail_guard([thread, original_priority]() {
    EXPECT_TRUE(SetThreadPriority(thread, original_priority));
  });
  const std::array cases {
    std::pair {low, THREAD_PRIORITY_BELOW_NORMAL},
    std::pair {normal, THREAD_PRIORITY_NORMAL},
    std::pair {high, THREAD_PRIORITY_ABOVE_NORMAL},
    std::pair {critical, THREAD_PRIORITY_HIGHEST},
  };
  for (const auto &[priority, expected] : cases) {
    platf::adjust_thread_priority(priority);
    EXPECT_EQ(GetThreadPriority(thread), expected);
  }
  platf::adjust_thread_priority(static_cast<platf::thread_priority_e>(-1));
  EXPECT_EQ(GetThreadPriority(thread), THREAD_PRIORITY_HIGHEST);
}

TEST_F(WindowsThreadDesktopTest, RestoresOriginalDesktopBeforeClosingAttachedOne) {
  run_on_new_thread([this]() {
    const auto original = current_desktop();
    {
      platf::thread_desktop_t thread_desktop;
      EXPECT_EQ(thread_desktop.get(), nullptr);
      ASSERT_EQ(thread_desktop.attach(std::move(first.desktop)), ERROR_SUCCESS);
      EXPECT_EQ(thread_desktop.get(), first.handle);
      EXPECT_EQ(current_desktop(), first.handle);
    }
    EXPECT_EQ(current_desktop(), original);
  });

  // Windows refuses to close a desktop a thread still uses
  EXPECT_FALSE(first.is_open());
}

TEST_F(WindowsThreadDesktopTest, RestoresOriginalDesktopWhenUnwinding) {
  run_on_new_thread([this]() {
    const auto original = current_desktop();
    EXPECT_THROW(
      {
        platf::thread_desktop_t thread_desktop;
        ASSERT_EQ(thread_desktop.attach(std::move(first.desktop)), ERROR_SUCCESS);
        throw std::runtime_error("unwind");
      },
      std::runtime_error
    );
    EXPECT_EQ(current_desktop(), original);
  });

  EXPECT_FALSE(first.is_open());
}

TEST_F(WindowsThreadDesktopTest, ClosesDesktopThatCantBeAttached) {
  run_on_new_thread([this]() {
    const auto original = current_desktop();
    const auto window = create_window();
    ASSERT_NE(window, nullptr);
    {
      platf::thread_desktop_t thread_desktop;
      EXPECT_NE(thread_desktop.attach(std::move(first.desktop)), ERROR_SUCCESS);
      EXPECT_EQ(thread_desktop.get(), nullptr);
      EXPECT_EQ(current_desktop(), original);
    }
    EXPECT_EQ(current_desktop(), original);
    DestroyWindow(window);
  });

  EXPECT_FALSE(first.is_open());
}

TEST_F(WindowsThreadDesktopTest, ClosesReplacedDesktopAfterSwitching) {
  run_on_new_thread([this]() {
    const auto original = current_desktop();
    {
      platf::thread_desktop_t thread_desktop;
      ASSERT_EQ(thread_desktop.attach(std::move(first.desktop)), ERROR_SUCCESS);
      ASSERT_EQ(thread_desktop.attach(std::move(second.desktop)), ERROR_SUCCESS);
      EXPECT_EQ(thread_desktop.get(), second.handle);
      EXPECT_EQ(current_desktop(), second.handle);
      EXPECT_FALSE(first.is_open());
    }
    EXPECT_EQ(current_desktop(), original);
  });

  EXPECT_FALSE(second.is_open());
}

TEST_F(WindowsThreadDesktopTest, KeepsAttachedDesktopOpenWhileThreadCantLeaveIt) {
  run_on_new_thread([this]() {
    const auto original = current_desktop();
    HWND window = nullptr;
    {
      platf::thread_desktop_t thread_desktop;
      ASSERT_EQ(thread_desktop.attach(std::move(first.desktop)), ERROR_SUCCESS);
      window = create_window();
      ASSERT_NE(window, nullptr);

      EXPECT_NE(thread_desktop.attach(std::move(second.desktop)), ERROR_SUCCESS);
      EXPECT_EQ(thread_desktop.get(), first.handle);
      EXPECT_EQ(current_desktop(), first.handle);
      EXPECT_TRUE(first.is_open());
    }
    // The window keeps the thread on the attached desktop, so its handle must stay valid
    EXPECT_EQ(current_desktop(), first.handle);
    EXPECT_TRUE(first.is_open());

    DestroyWindow(window);
    EXPECT_TRUE(SetThreadDesktop(original));
    EXPECT_TRUE(CloseDesktop(first.handle));
  });

  EXPECT_FALSE(second.is_open());
}

TEST_F(WindowsThreadDesktopTest, RunsDisplayDeviceCallsOnInputDesktop) {
  platf::desktop_t input {OpenInputDesktop(DF_ALLOWOTHERACCOUNTHOOK, FALSE, GENERIC_ALL)};
  if (!input) {
    GTEST_SKIP() << "Can't open the input desktop";
  }
  const auto expected = desktop_name(input.get());
  ASSERT_FALSE(expected.empty());
  callback_desktops_t desktops;

  run_on_new_thread([this, &desktops, &expected]() {
    platf::thread_desktop_t caller;
    ASSERT_EQ(caller.attach(std::move(first.desktop)), ERROR_SUCCESS);
    const auto reset = util::fail_guard([]() {
      display_device::test_reset_display_device();
    });
    display_device::test_install_settings_manager(std::make_unique<desktop_recording_manager_t>(desktops), display_device::test_make_watched_persistence());

    EXPECT_EQ(display_device::enumerate_devices().size(), 1u);
    EXPECT_EQ(desktops.enumerated_on, expected);
    EXPECT_EQ(current_desktop(), first.handle);
    EXPECT_EQ(display_device::map_output_name("panel"), "panel");
    EXPECT_EQ(current_desktop(), first.handle);
    display_device::configure_display(display_device::SingleDisplayConfiguration {});
    EXPECT_EQ(current_desktop(), first.handle);
    display_device::revert_configuration();
    EXPECT_EQ(current_desktop(), first.handle);
  });

  EXPECT_EQ(desktops.enumerated_on, expected);
  EXPECT_EQ(desktops.mapped_on, expected);
  EXPECT_EQ(desktops.applied_on, expected);
  EXPECT_EQ(desktops.reverted_on, expected);
}

TEST(WindowsInputDesktopTest, GuardRestoresThreadDesktop) {
  HDESK input = nullptr;
  std::wstring input_name;

  run_on_new_thread([&input, &input_name]() {
    const auto original = current_desktop();
    {
      platf::input_desktop_guard_t guard;
      input = guard.get();
      input_name = desktop_name(input);
      EXPECT_EQ(current_desktop(), input ? input : original);
    }
    EXPECT_EQ(current_desktop(), original);
  });

  if (input) {
    EXPECT_NE(desktop_name(input), input_name);
  }
}

TEST(WindowsInputDesktopTest, SyncThreadDesktopReplacesInputDesktopAndClosesItAtThreadExit) {
  HDESK first = nullptr;
  HDESK second = nullptr;
  std::wstring name;

  run_on_new_thread([&first, &second, &name]() {
    first = platf::syncThreadDesktop();
    if (!first) {
      return;
    }
    name = desktop_name(first);
    EXPECT_EQ(current_desktop(), first);

    second = platf::syncThreadDesktop();
    ASSERT_NE(second, nullptr);
    EXPECT_EQ(current_desktop(), second);
    EXPECT_NE(desktop_name(first), name);
  });

  if (!first) {
    GTEST_SKIP() << "Can't attach to the input desktop";
  }
  EXPECT_NE(desktop_name(second), name);
}
#endif
