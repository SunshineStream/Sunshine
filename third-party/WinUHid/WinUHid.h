/**
 * @file third-party/WinUHid/WinUHid.h
 * @brief Public WinUHid user-mode API declarations.
 *
 * Vendored from https://github.com/cgutman/WinUHid under the adjacent MIT
 * license. Sunshine loads this API dynamically so builds and runtime operation
 * do not require WinUHid to be present.
 */
#pragma once

#ifdef __cplusplus
  #define WINUHID_EXTERN_C extern "C"
#else
  #define WINUHID_EXTERN_C
#endif

#if defined(WINUHID_STATIC)
  #define WINUHID_API WINUHID_EXTERN_C
#elif defined(WINUHID_EXPORTS)
  #define WINUHID_API WINUHID_EXTERN_C __declspec(dllexport)
#else
  #define WINUHID_API WINUHID_EXTERN_C __declspec(dllimport)
#endif

/**
 * @brief Operations that a virtual device wants to service from HID clients.
 */
typedef enum _WINUHID_EVENT_TYPE {
  WINUHID_EVENT_NONE = 0x0,
  WINUHID_EVENT_GET_FEATURE = 0x1,
  WINUHID_EVENT_SET_FEATURE = 0x2,
  WINUHID_EVENT_WRITE_REPORT = 0x4,
  WINUHID_EVENT_READ_REPORT = 0x8,
} WINUHID_EVENT_TYPE, *PWINUHID_EVENT_TYPE;

#define WINUHID_EVENT_TYPE_IS_READ(x) ((x) == WINUHID_EVENT_GET_FEATURE || (x) == WINUHID_EVENT_READ_REPORT)
#define WINUHID_EVENT_TYPE_IS_WRITE(x) ((x) == WINUHID_EVENT_SET_FEATURE || (x) == WINUHID_EVENT_WRITE_REPORT)

#include <pshpack1.h>

/**
 * @brief Parameters used to create one WinUHid virtual HID device.
 */
typedef struct _WINUHID_DEVICE_CONFIG {
  WINUHID_EVENT_TYPE SupportedEvents;  ///< Host requests handled by the caller.
  USHORT VendorID;  ///< USB-style vendor identifier.
  USHORT ProductID;  ///< USB-style product identifier.
  USHORT VersionNumber;  ///< USB-style device version.
  USHORT ReportDescriptorLength;  ///< HID report descriptor byte count.
  LPCVOID ReportDescriptor;  ///< HID report descriptor bytes.
  GUID ContainerId;  ///< Optional PnP container identifier.
  PCWSTR InstanceID;  ///< Optional stable device instance identifier.
  PCWSTR HardwareIDs;  ///< Optional REG_MULTI_SZ additional hardware IDs.
  UINT ReadReportPeriodUs;  ///< Optional read-report throttle period.
} WINUHID_DEVICE_CONFIG, *PWINUHID_DEVICE_CONFIG;
typedef CONST WINUHID_DEVICE_CONFIG *PCWINUHID_DEVICE_CONFIG;

typedef ULONG WINUHID_REQUEST_ID;  ///< Opaque WinUHid request identifier.

/**
 * @brief Request delivered by WinUHid for an enabled host operation.
 */
typedef struct _WINUHID_EVENT {
  WINUHID_EVENT_TYPE Type;  ///< Operation kind.
  WINUHID_REQUEST_ID RequestId;  ///< Opaque request identifier.
  UCHAR ReportId;  ///< HID report identifier, or zero for unnumbered reports.
  union {
    struct {
      ULONG DataLength;  ///< Number of bytes in Data.
      UCHAR Data[ANYSIZE_ARRAY];  ///< Host-provided report bytes.
    } Write;
    struct {
      ULONG DataLength;  ///< Maximum requested response size.
    } Read;
  };
} WINUHID_EVENT, *PWINUHID_EVENT;
typedef CONST WINUHID_EVENT *PCWINUHID_EVENT;

#include <poppack.h>

typedef struct _WINUHID_DEVICE *PWINUHID_DEVICE;  ///< Opaque WinUHid virtual device.

/**
 * @brief Callback invoked for enabled WinUHid host operations.
 *
 * @param CallbackContext Caller-provided context.
 * @param Device Device that produced the event.
 * @param Event Host operation to complete.
 */
typedef VOID WINUHID_EVENT_CALLBACK(PVOID CallbackContext, PWINUHID_DEVICE Device, PCWINUHID_EVENT Event);
typedef WINUHID_EVENT_CALLBACK *PWINUHID_EVENT_CALLBACK;  ///< WinUHid event callback pointer.

WINUHID_API DWORD WinUHidGetDriverInterfaceVersion(VOID);
WINUHID_API PWINUHID_DEVICE WinUHidCreateDevice(PCWINUHID_DEVICE_CONFIG Config);
WINUHID_API BOOL WinUHidSubmitInputReport(PWINUHID_DEVICE Device, LPCVOID Report, DWORD ReportSize);
WINUHID_API BOOL WinUHidStartDevice(PWINUHID_DEVICE Device, PWINUHID_EVENT_CALLBACK EventCallback, PVOID CallbackContext);
WINUHID_API PCWINUHID_EVENT WinUHidPollEvent(PWINUHID_DEVICE Device, DWORD TimeoutMillis);
WINUHID_API VOID WinUHidCompleteWriteEvent(PWINUHID_DEVICE Device, PCWINUHID_EVENT Event, BOOL Success);
WINUHID_API VOID WinUHidCompleteReadEvent(PWINUHID_DEVICE Device, PCWINUHID_EVENT Event, LPCVOID Data, DWORD DataLength);
WINUHID_API VOID WinUHidStopDevice(PWINUHID_DEVICE Device);
WINUHID_API VOID WinUHidDestroyDevice(PWINUHID_DEVICE Device);
