/**
 * @file src/platform/windows/text_context.cpp
 * @brief Event-driven UI Automation client for the interactive streaming desktop.
 */
#include "text_context.h"

#include <algorithm>
#include <array>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <UIAutomation.h>
#include <Windows.h>
#include <winrt/base.h>
#include <wrl/client.h>

namespace text_context::windows {
  namespace {
    using Microsoft::WRL::ComPtr;

    struct hit_request_t {
      POINT point;
      HWND window;
      std::weak_ptr<target_t> target;
    };

    struct signal_t {
      std::mutex mutex;
      std::condition_variable changed;
      bool pending = false;
      std::vector<hit_request_t> hits;

      void wake() {
        std::lock_guard lock(mutex);
        pending = true;
        changed.notify_one();
      }

      void queue_hit(hit_request_t hit) {
        std::lock_guard lock(mutex);
        std::erase_if(hits, [](const auto &queued) {
          return queued.target.expired();
        });
        hits.push_back(std::move(hit));
        pending = true;
        changed.notify_one();
      }
    };

    struct focus_handler_t: winrt::implements<focus_handler_t, IUIAutomationFocusChangedEventHandler, winrt::non_agile> {  // NOSONAR(cpp:S110): C++/WinRT supplies the IUnknown implementation and manages outstanding UIA callback references.

      explicit focus_handler_t(std::shared_ptr<signal_t> notifications):
          signal(std::move(notifications)) {}

      HRESULT STDMETHODCALLTYPE HandleFocusChangedEvent(IUIAutomationElement *) noexcept override {
        signal->wake();
        return S_OK;
      }

    private:
      std::shared_ptr<signal_t> signal;
    };

    bool on_user_desktop() {
      // A SYSTEM-hosted stream can switch to Winlogon or UAC. Only query the ordinary user desktop.
      HDESK desktop = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
      if (!desktop) {
        return false;
      }
      std::array<wchar_t, 64> name {};
      DWORD size {};
      const bool ordinary = GetUserObjectInformationW(desktop, UOI_NAME, name.data(), sizeof(name), &size) &&
                            CompareStringOrdinal(name.data(), -1, L"Default", -1, TRUE) == CSTR_EQUAL;
      CloseDesktop(desktop);
      return ordinary;
    }

    element_id identity_of(IUIAutomationElement *element) {
      SAFEARRAY *raw = nullptr;
      if (FAILED(element->GetRuntimeId(&raw)) || !raw) {
        return {};
      }
      std::unique_ptr<SAFEARRAY, decltype(&SafeArrayDestroy)> id(raw, &SafeArrayDestroy);
      LONG first {};
      LONG last {};
      if (SafeArrayGetDim(raw) != 1 || FAILED(SafeArrayGetLBound(raw, 1, &first)) || FAILED(SafeArrayGetUBound(raw, 1, &last))) {
        return {};
      }
      element_id result;
      for (LONG i = first; i <= last; ++i) {
        int part {};
        if (FAILED(SafeArrayGetElement(raw, &i, &part))) {
          return {};
        }
        result.push_back(part);
      }
      return result;
    }

    element_id hit_editor(IUIAutomation *automation, const hit_request_t &request) {
      ComPtr<IUIAutomationElement> hit;
      ComPtr<IUIAutomationTreeWalker> walker;
      if (!on_user_desktop() || WindowFromPhysicalPoint(request.point) != request.window || FAILED(automation->ElementFromPoint(request.point, &hit)) || FAILED(automation->get_RawViewWalker(&walker)) || !walker) {
        return {};
      }
      while (hit && !request.target.expired()) {
        CONTROLTYPEID type {};
        if (FAILED(hit->get_CurrentControlType(&type))) {
          return {};
        }
        if (type == UIA_EditControlTypeId) {
          return identity_of(hit.Get());
        }
        ComPtr<IUIAutomationElement> parent;
        if (FAILED(walker->GetParentElement(hit.Get(), &parent))) {
          return {};
        }
        hit = std::move(parent);
      }
      return {};
    }

    /** @brief Inspect the focused editor without requesting its contents. */
    std::optional<editor_t> inspect(IUIAutomation *automation) {
      if (!on_user_desktop()) {
        return std::nullopt;
      }
      ComPtr<IUIAutomationElement> element;
      CONTROLTYPEID type {};
      BOOL focused {};
      BOOL enabled {};
      BOOL readonly {};
      BOOL password {};
      RECT bounds {};
      ComPtr<IUIAutomationValuePattern> value;
      if (FAILED(automation->GetFocusedElement(&element)) || !element) {
        return std::nullopt;
      }
      if (FAILED(element->get_CurrentControlType(&type)) || type != UIA_EditControlTypeId) {
        return std::nullopt;
      }
      if (FAILED(element->get_CurrentHasKeyboardFocus(&focused)) || !focused || FAILED(element->get_CurrentIsEnabled(&enabled)) || !enabled) {
        return std::nullopt;
      }
      if (FAILED(element->GetCurrentPatternAs(UIA_ValuePatternId, IID_PPV_ARGS(&value))) || !value || FAILED(value->get_CurrentIsReadOnly(&readonly)) || readonly) {
        return std::nullopt;
      }
      if (FAILED(element->get_CurrentBoundingRectangle(&bounds)) || IsRectEmpty(&bounds) || FAILED(element->get_CurrentIsPassword(&password))) {
        return std::nullopt;
      }
      editor_t editor {{bounds.left, bounds.top, bounds.right, bounds.bottom}, {}, password != FALSE, identity_of(element.Get())};
      if (editor.identity.empty()) {
        return std::nullopt;
      }
      UIA_HWND native {};
      if (SUCCEEDED(element->get_CurrentNativeWindowHandle(&native))) {
        editor.native_handle = reinterpret_cast<std::uintptr_t>(native);
      }
      // Win32 supplies a physical caret for native editors. Other providers can fall back to the click anchor.
      GUITHREADINFO gui {};
      gui.cbSize = sizeof(gui);
      if (const auto foreground = GetForegroundWindow(); foreground && GetGUIThreadInfo(GetWindowThreadProcessId(foreground, nullptr), &gui) && gui.hwndCaret) {
        POINT tl {gui.rcCaret.left, gui.rcCaret.top};
        POINT br {gui.rcCaret.right, gui.rcCaret.bottom};
        if (ClientToScreen(gui.hwndCaret, &tl) && ClientToScreen(gui.hwndCaret, &br) && br.y > tl.y && editor.bounds.contains(tl.x, tl.y)) {
          editor.caret = rect_t {tl.x, tl.y, std::max(tl.x + 1, br.x), br.y};
        }
      }
      return editor;
    }

    struct service_t {
      std::mutex lifecycle;
      std::mutex state_mutex;
      router_t router;
      std::shared_ptr<signal_t> signal;
      std::jthread worker;
    };

    service_t &service() {
      static service_t instance;
      return instance;
    }

    void bind_hit(IUIAutomation *automation, const hit_request_t &hit) {
      if (hit.target.expired()) {
        return;
      }
      auto identity = hit_editor(automation, hit);
      std::lock_guard lock(service().state_mutex);
      // Release/cancellation destroys an unresolved target. A late provider result cannot resurrect it.
      if (auto target = hit.target.lock()) {
        target->identity = std::move(identity);
      }
    }

    void observe_focus(IUIAutomation *automation) {
      auto &state = service();
      std::uint64_t generation;
      {
        std::lock_guard lock(state.state_mutex);
        if (!state.router.interested(clock_t::now())) {
          return;
        }
        generation = state.router.generation();
      }
      auto editor = inspect(automation);
      std::lock_guard lock(state.state_mutex);
      state.router.observe(generation, std::move(editor), clock_t::now());
    }

    void listen(std::stop_token token, const std::shared_ptr<signal_t> &notifications) {
      ComPtr<IUIAutomation> automation;
      if (FAILED(CoCreateInstance(__uuidof(CUIAutomation8), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&automation)))) {
        return;
      }
      if (ComPtr<IUIAutomation2> settings; SUCCEEDED(automation.As(&settings))) {
        settings->put_ConnectionTimeout(1000);
        settings->put_TransactionTimeout(1000);
      }
      auto handler = winrt::make_self<focus_handler_t>(notifications);
      if (FAILED(automation->AddFocusChangedEventHandler(nullptr, handler.get()))) {
        return;
      }
      std::stop_callback stop_wake(token, [notifications] {
        notifications->wake();
      });
      while (!token.stop_requested()) {
        std::vector<hit_request_t> hits;
        {
          std::unique_lock lock(notifications->mutex);
          notifications->changed.wait(lock, [&notifications] {
            return notifications->pending;
          });
          notifications->pending = false;
          hits.swap(notifications->hits);
        }
        for (const auto &hit : hits) {
          bind_hit(automation.Get(), hit);
        }
        observe_focus(automation.Get());
      }
      automation->RemoveFocusChangedEventHandler(handler.get());
    }

    void run(std::stop_token token, const std::shared_ptr<signal_t> &notifications) {
      if (SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {
        listen(token, notifications);
        CoUninitialize();
      }
    }
  }  // namespace

  void start(session_id id) {
    auto &state = service();
    std::scoped_lock lock(state.lifecycle, state.state_mutex);
    state.router.subscribe(id);
    if (!state.worker.joinable()) {
      state.signal = std::make_shared<signal_t>();
      state.worker = std::jthread(run, state.signal);
    }
  }

  void stop(session_id id) {
    auto &state = service();
    std::lock_guard guard(state.lifecycle);
    {
      std::lock_guard lock(state.state_mutex);
      state.router.unsubscribe(id);
      if (!state.router.empty()) {
        return;
      }
      state.signal.reset();
    }
    if (state.worker.joinable()) {
      state.worker.request_stop();
      state.worker.join();
    }
  }

  void pointer(session_id id, std::uint64_t key, action_e action, int x, int y, rect_t capture) {
    auto &state = service();
    std::lock_guard lock(state.state_mutex);
    std::shared_ptr<target_t> target;
    if (action == action_e::down && state.signal && capture.contains(x, y) && on_user_desktop()) {
      const POINT point {x, y};
      const auto window = WindowFromPhysicalPoint(point);
      if (window) {
        target = std::make_shared<target_t>();
        std::array<wchar_t, 64> name {};
        if (GetClassNameW(window, name.data(), name.size()) && CompareStringOrdinal(name.data(), -1, L"Edit", -1, TRUE) == CSTR_EQUAL) {
          // Native Edit has its own HWND. This also identifies taps too short for a provider round trip.
          target->native_edit = reinterpret_cast<std::uintptr_t>(window);
        } else {
          state.signal->queue_hit({point, window, target});
        }
      }
    }
    if (state.router.pointer(id, key, action, {x, y}, capture, clock_t::now(), std::move(target)) && state.signal) {
      state.signal->wake();
    }
  }

  std::vector<packet_t> drain(session_id id) {
    auto &state = service();
    std::lock_guard lock(state.state_mutex);
    return state.router.drain(id);
  }
}  // namespace text_context::windows
