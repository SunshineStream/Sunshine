/**
 * @file tools/windows-installer/setup.cpp
 * @brief Installation policy for the Sunshine WiX standard bootstrapper.
 */

#include <memory>

// WiX headers use Windows types and each preceding header's declarations.
// clang-format off
#include <Windows.h>
#include <CommCtrl.h>
#include <Msi.h>

#include <BootstrapperEngine.h>
#include <BootstrapperApplication.h>
#include <BAFunctions.h>
// clang-format on

namespace {
  /**
   * @brief Retain the setup guard until shutdown, even if the DLL stays loaded.
   * @param handle Newly acquired mutex, or nullptr to release the guard.
   */
  void set_setup_mutex(HANDLE handle) {
    static std::unique_ptr<void, decltype(&CloseHandle)> guard {nullptr, &CloseHandle};
    guard.reset(handle);
  }
}  // namespace

/**
 * @brief Stop a competing setup before the standard bootstrapper starts detection.
 * @details Failing BAFunctionsCreate unloads this extension before shutdown. Burn can then run
 *          detection and remove the active setup's registration during elevated cleanup.
 * @param message Event forwarded by the standard bootstrapper.
 * @param args Window message arguments for the standard bootstrapper.
 * @param results Window procedure result or shutdown action to return to WiX.
 * @return S_OK for handled messages or E_NOTIMPL for the default behavior.
 */
extern "C" HRESULT WINAPI RejectOverlappingSetup(BA_FUNCTIONS_MESSAGE message, LPVOID args, LPVOID results, LPVOID) {
  if (message == BA_FUNCTIONS_MESSAGE_WNDPROC && static_cast<const BA_FUNCTIONS_WNDPROC_ARGS *>(args)->uMsg == WM_NCCREATE) {
    // Veto creation of the setup window, including the hidden window used by quiet installs.
    auto &window = *static_cast<BA_FUNCTIONS_WNDPROC_RESULTS *>(results);
    window.fProcessed = TRUE;
    window.lResult = FALSE;
    SetLastError(ERROR_INSTALL_ALREADY_RUNNING);
    return S_OK;
  }
  if (message == BA_FUNCTIONS_MESSAGE_ONSHUTDOWN) {
    static_cast<BA_ONSHUTDOWN_RESULTS *>(results)->action = BOOTSTRAPPER_SHUTDOWN_ACTION_SKIP_CLEANUP;
    return S_OK;
  }
  return E_NOTIMPL;
}

/**
 * @brief Allow a requested build to replace a newer related Sunshine bundle.
 * @details WiX's PFN_BA_FUNCTIONS_PROC uses C linkage and message-specific argument and result types.
 * @param message Event forwarded by the standard bootstrapper.
 * @param results Burn's proposed response to the event.
 * @param context Command owned by the bootstrapper for this session.
 * @return S_OK for handled messages or E_NOTIMPL for the default behavior.
 */
extern "C" HRESULT WINAPI SunshineSetupEvent(BA_FUNCTIONS_MESSAGE message, LPVOID, LPVOID results, LPVOID context) {
  if (message == BA_FUNCTIONS_MESSAGE_ONPLANRELATEDBUNDLETYPE) {
    const auto &command = *static_cast<const BOOTSTRAPPER_COMMAND *>(context);
    auto &plan = *static_cast<BA_ONPLANRELATEDBUNDLETYPE_RESULTS *>(results);
    // Sunshine's MSI allows switching in either direction between PR and release builds.
    const bool installing = command.action == BOOTSTRAPPER_ACTION_INSTALL && command.relationType == BOOTSTRAPPER_RELATION_NONE;
    if (installing && plan.requestedType == BOOTSTRAPPER_RELATED_BUNDLE_PLAN_TYPE_DOWNGRADE) {
      plan.requestedType = BOOTSTRAPPER_RELATED_BUNDLE_PLAN_TYPE_UPGRADE;
    }
    return S_OK;
  }

  // WiX requires success when loading the theme and handles unprocessed window messages itself.
  return message == BA_FUNCTIONS_MESSAGE_ONTHEMELOADED ? S_OK : E_NOTIMPL;
}

/**
 * @brief Reject overlapping setup sessions before Burn detects installed packages.
 * @param args Bootstrapper initialization arguments.
 * @param results Event handler and session context returned to WiX.
 * @return S_OK after choosing the session callback or a failure on an unexpected mutex error.
 */
extern "C" HRESULT WINAPI BAFunctionsCreate(const BA_FUNCTIONS_CREATE_ARGS *args, BA_FUNCTIONS_CREATE_RESULTS *results) {
  auto *command = args->pBootstrapperCreateArgs->pCommand;
  // Burn starts the previous bundle to remove it during an upgrade.
  if (command->relationType == BOOTSTRAPPER_RELATION_NONE) {
    const auto guard = CreateMutexW(nullptr, FALSE, L"Global\\SunshineSetup-863ACB3E-6886-44FD-81B7-CBEEDB93B3C1");
    const auto error = GetLastError();
    if (!guard && error != ERROR_ACCESS_DENIED) {
      return HRESULT_FROM_WIN32(error);
    }
    // Another account's setup can hold the global mutex without granting us full access.
    if (!guard || error == ERROR_ALREADY_EXISTS) {
      if (guard) {
        CloseHandle(guard);
      }
      results->pfnBAFunctionsProc = RejectOverlappingSetup;
      results->pvBAFunctionsProcContext = nullptr;
      return S_OK;
    }
    set_setup_mutex(guard);
  }

  results->pfnBAFunctionsProc = SunshineSetupEvent;
  results->pvBAFunctionsProcContext = command;
  return S_OK;
}

/**
 * @brief Release the setup guard after the bootstrapper finishes, including rollback.
 */
extern "C" void WINAPI BAFunctionsDestroy(const BA_FUNCTIONS_DESTROY_ARGS *, BA_FUNCTIONS_DESTROY_RESULTS *) {
  set_setup_mutex(nullptr);
}
