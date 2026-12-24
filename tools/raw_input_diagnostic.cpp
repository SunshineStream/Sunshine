/**
 * @file tools/raw_input_diagnostic.cpp
 * @brief Console diagnostic for Windows Raw Input keyboard and mouse events.
 */

// platform includes
#include <Windows.h>

// standard includes
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <set>
#include <string>
#include <vector>

namespace {
  HWND message_window = nullptr;  ///< Hidden window receiving Raw Input messages.
  std::set<HANDLE> described_devices;  ///< Devices whose identity was already printed.

  /**
   * @brief Print identity information for a Raw Input device once.
   *
   * @param device Raw Input device handle.
   */
  void describe_device(HANDLE device) {
    if (!described_devices.insert(device).second) {
      return;
    }

    UINT name_size = 0;
    GetRawInputDeviceInfoW(device, RIDI_DEVICENAME, nullptr, &name_size);
    std::wstring name(name_size, L'\0');
    if (name_size != 0) {
      GetRawInputDeviceInfoW(device, RIDI_DEVICENAME, name.data(), &name_size);
      if (!name.empty() && name.back() == L'\0') {
        name.pop_back();
      }
    }

    RID_DEVICE_INFO info {};
    info.cbSize = sizeof(info);
    UINT info_size = sizeof(info);
    const auto has_info = GetRawInputDeviceInfoW(device, RIDI_DEVICEINFO, &info, &info_size) != static_cast<UINT>(-1);

    std::wcout << L"Device handle=" << device << L" name=" << name;
    if (has_info && info.dwType == RIM_TYPEHID) {
      std::wcout << L" VID=0x" << std::hex << std::setw(4) << std::setfill(L'0') << info.hid.dwVendorId
                 << L" PID=0x" << std::setw(4) << info.hid.dwProductId << std::dec;
    }
    std::wcout << L" type=" << (has_info ? info.dwType : static_cast<DWORD>(-1)) << L'\n';
  }

  /**
   * @brief Decode and print one WM_INPUT message.
   *
   * @param raw_input_handle Handle carried by WM_INPUT.
   */
  void print_raw_input(HRAWINPUT raw_input_handle) {
    UINT size = 0;
    if (GetRawInputData(raw_input_handle, RID_INPUT, nullptr, &size, sizeof(RAWINPUTHEADER)) != 0 || size == 0) {
      return;
    }

    std::vector<std::uint8_t> buffer(size);
    if (GetRawInputData(raw_input_handle, RID_INPUT, buffer.data(), &size, sizeof(RAWINPUTHEADER)) != size) {
      return;
    }

    const auto *input = reinterpret_cast<const RAWINPUT *>(buffer.data());
    describe_device(input->header.hDevice);
    if (input->header.dwType == RIM_TYPEKEYBOARD) {
      const auto &keyboard = input->data.keyboard;
      std::cout << "Keyboard device=" << input->header.hDevice
                << " make=0x" << std::hex << keyboard.MakeCode
                << " flags=0x" << keyboard.Flags
                << " vkey=0x" << keyboard.VKey
                << " message=0x" << keyboard.Message << std::dec
                << ((keyboard.Flags & RI_KEY_BREAK) ? " break" : " make") << '\n';
    } else if (input->header.dwType == RIM_TYPEMOUSE) {
      const auto &mouse = input->data.mouse;
      std::cout << "Mouse device=" << input->header.hDevice
                << " dx=" << mouse.lLastX
                << " dy=" << mouse.lLastY
                << " buttonFlags=0x" << std::hex << mouse.usButtonFlags
                << " buttonData=0x" << mouse.usButtonData << std::dec << '\n';
    }
  }

  /**
   * @brief Hidden window procedure for Raw Input messages.
   *
   * @param window Window handle.
   * @param message Window message identifier.
   * @param wparam First message parameter.
   * @param lparam Second message parameter.
   * @return Message processing result.
   */
  LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_INPUT) {
      print_raw_input(reinterpret_cast<HRAWINPUT>(lparam));
      return 0;
    }
    if (message == WM_CLOSE) {
      DestroyWindow(window);
      return 0;
    }
    if (message == WM_DESTROY) {
      PostQuitMessage(0);
      return 0;
    }
    return DefWindowProcW(window, message, wparam, lparam);
  }

  /**
   * @brief Stop the diagnostic when the console receives Ctrl+C.
   *
   * @param control_type Console control event.
   * @return True when the event was handled.
   */
  BOOL WINAPI console_control_handler(DWORD control_type) {
    if (control_type == CTRL_C_EVENT || control_type == CTRL_BREAK_EVENT || control_type == CTRL_CLOSE_EVENT) {
      if (message_window) {
        PostMessageW(message_window, WM_CLOSE, 0, 0);
      }
      return TRUE;
    }
    return FALSE;
  }
}  // namespace

/**
 * @brief Register keyboard and mouse Raw Input devices and print WM_INPUT data.
 *
 * @return Zero on clean shutdown, otherwise nonzero.
 */
int main() {
  const auto instance = GetModuleHandleW(nullptr);
  WNDCLASSW window_class {};
  window_class.lpfnWndProc = window_proc;
  window_class.hInstance = instance;
  window_class.lpszClassName = L"SunshineRawInputDiagnostic";
  if (!RegisterClassW(&window_class)) {
    std::cerr << "RegisterClassW failed: " << GetLastError() << '\n';
    return 1;
  }

  message_window = CreateWindowExW(
    0,
    window_class.lpszClassName,
    L"Sunshine Raw Input Diagnostic",
    0,
    0,
    0,
    0,
    0,
    HWND_MESSAGE,
    nullptr,
    instance,
    nullptr
  );
  if (!message_window) {
    std::cerr << "CreateWindowExW failed: " << GetLastError() << '\n';
    return 1;
  }

  const RAWINPUTDEVICE devices[] {
    {0x01, 0x06, RIDEV_INPUTSINK | RIDEV_DEVNOTIFY, message_window},  // Keyboard.
    {0x01, 0x02, RIDEV_INPUTSINK | RIDEV_DEVNOTIFY, message_window},  // Mouse.
  };
  if (!RegisterRawInputDevices(devices, static_cast<UINT>(std::size(devices)), sizeof(RAWINPUTDEVICE))) {
    std::cerr << "RegisterRawInputDevices failed: " << GetLastError() << '\n';
    return 1;
  }

  SetConsoleCtrlHandler(console_control_handler, TRUE);
  std::cout << "Listening for Raw Input keyboard and mouse events. Press Ctrl+C to stop.\n";

  MSG message {};
  while (GetMessageW(&message, nullptr, 0, 0) > 0) {
    TranslateMessage(&message);
    DispatchMessageW(&message);
  }
  return 0;
}
