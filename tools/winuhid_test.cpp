/**
 * @file tools/winuhid_test.cpp
 * @brief Standalone WinUHid keyboard and relative mouse smoke test.
 */

// platform includes
#include <Windows.h>

// standard includes
#include <chrono>
#include <cstdint>
#include <iostream>
#include <thread>

// local includes
#include "src/platform/common.h"
#include "src/platform/windows/winuhid_input.h"

using namespace std::chrono_literals;

namespace {
  /**
   * @brief Press and release one key through the WinUHid keyboard.
   *
   * @param input Active WinUHid input backend.
   * @param key_code Windows virtual-key code.
   */
  void tap_key(platf::winuhid::input_t &input, std::uint16_t key_code) {
    input.keyboard_update(key_code, false, 0);
    std::this_thread::sleep_for(50ms);
    input.keyboard_update(key_code, true, 0);
  }

  /**
   * @brief Press and release one mouse button through the WinUHid mouse.
   *
   * @param input Active WinUHid input backend.
   * @param button Sunshine/Moonlight mouse button index.
   */
  void click_button(platf::winuhid::input_t &input, int button) {
    input.button_mouse(button, false);
    std::this_thread::sleep_for(50ms);
    input.button_mouse(button, true);
  }
}  // namespace

/**
 * @brief Run the standalone WinUHid input smoke test.
 *
 * @return Zero on success, otherwise nonzero.
 */
int main() {
  std::cout << "WinUHid smoke test: input will begin in two seconds.\n"
               "Focus a disposable test window and keep the pointer away from destructive controls.\n";

  platf::winuhid::input_t input;
  if (!input.init()) {
    std::cerr << "Unable to initialize WinUHid. Run elevated or as SYSTEM, install the driver, "
                 "and place WinUHid.dll next to this executable.\n";
    return 1;
  }

  std::this_thread::sleep_for(2s);
  tap_key(input, 'A');
  tap_key(input, 'W');
  tap_key(input, VK_LSHIFT);
  tap_key(input, VK_LCONTROL);
  tap_key(input, VK_LMENU);

  input.move_mouse(350, 0);
  input.move_mouse(-350, 100);
  click_button(input, BUTTON_LEFT);
  click_button(input, BUTTON_RIGHT);
  click_button(input, BUTTON_MIDDLE);
  click_button(input, BUTTON_X1);
  click_button(input, BUTTON_X2);
  input.scroll(120);
  input.hscroll(120);

  input.release_all();
  std::cout << "WinUHid smoke test completed. Verify the event source with raw-input-diagnostic.\n";
  return 0;
}
