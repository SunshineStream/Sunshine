# Publisher Metadata
set(SUNSHINE_PUBLISHER_NAME "Third Party Publisher"
        CACHE STRING "The name of the publisher (not developer) of the application.")
set(SUNSHINE_PUBLISHER_WEBSITE ""
        CACHE STRING "The URL of the publisher's website.")
set(SUNSHINE_PUBLISHER_ISSUE_URL "https://app.lizardbyte.dev/support"
        CACHE STRING "The URL of the publisher's support site or issue tracker.
        If you provide a modified version of Sunshine, we kindly request that you use your own url.")

# Package defaults for update checks. Running the action always requires user opt-in.
set(SUNSHINE_DEFAULT_UPDATE_SOURCE "github" CACHE STRING "Default update source for this package.")
set(SUNSHINE_DEFAULT_UPDATE_CHECK_COMMAND "" CACHE STRING "Local version probe for a custom update source.")
set(SUNSHINE_DEFAULT_UPDATE_COMMAND "" CACHE STRING "Optional upgrade command for this package.")
set(SUNSHINE_CLOUDSMITH_TARGET "" CACHE STRING "Cloudsmith distro/release/architecture for this package.")
set(_update_sources github winget homebrew cloudsmith pacman aur flathub copr custom)
set_property(CACHE SUNSHINE_DEFAULT_UPDATE_SOURCE PROPERTY STRINGS ${_update_sources})
if(NOT SUNSHINE_DEFAULT_UPDATE_SOURCE IN_LIST _update_sources)
    message(FATAL_ERROR "Unknown SUNSHINE_DEFAULT_UPDATE_SOURCE: ${SUNSHINE_DEFAULT_UPDATE_SOURCE}")
endif()
if(SUNSHINE_DEFAULT_UPDATE_SOURCE STREQUAL "custom" AND SUNSHINE_DEFAULT_UPDATE_CHECK_COMMAND STREQUAL "")
    message(FATAL_ERROR "A custom update source requires SUNSHINE_DEFAULT_UPDATE_CHECK_COMMAND.")
endif()
if(SUNSHINE_DEFAULT_UPDATE_SOURCE STREQUAL "cloudsmith")
    if(NOT SUNSHINE_CLOUDSMITH_TARGET MATCHES "^[a-z0-9]+/[a-z0-9.]+/[a-z0-9_]+$")
        message(FATAL_ERROR "Cloudsmith needs SUNSHINE_CLOUDSMITH_TARGET, e.g. ubuntu/noble/amd64.")
    endif()
else()
    set(SUNSHINE_CLOUDSMITH_TARGET "")
endif()

# Keep quotes, backslashes and list separators out of compiler command-line definitions.
foreach(update_option IN ITEMS SUNSHINE_DEFAULT_UPDATE_CHECK_COMMAND SUNSHINE_DEFAULT_UPDATE_COMMAND)
    if("${${update_option}}" MATCHES "[\r\n]")
        message(FATAL_ERROR "${update_option} must be a single command line.")
    endif()
    string(REPLACE "\\" "\\\\" ${update_option}_ESCAPED "${${update_option}}")
endforeach()
configure_file(cmake/prep/update_defaults.h.in generated/sunshine/update_defaults.h @ONLY ESCAPE_QUOTES)

# Embed the same definitions that Vite imports, including in packages with prebuilt Web UI assets.
set(SUNSHINE_SETTINGS_FILE "${CMAKE_SOURCE_DIR}/src_assets/common/assets/web/configs/config_tabs.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${SUNSHINE_SETTINGS_FILE}")
file(READ "${SUNSHINE_SETTINGS_FILE}" SUNSHINE_SETTINGS_SCHEMA)
configure_file(cmake/prep/settings_schema.h.in generated/sunshine/settings_schema.h @ONLY)
unset(SUNSHINE_SETTINGS_SCHEMA)

option(BUILD_DOCS "Build documentation" ON)
option(BUILD_TESTS "Build tests" ON)
option(NPM_OFFLINE "Use offline npm packages. You must ensure packages are in your npm cache." OFF)

option(BUILD_WERROR "Enable -Werror flag." OFF)

# if this option is set, the build will exit after configuring special package configuration files
option(SUNSHINE_CONFIGURE_ONLY "Configure special files only, then exit." OFF)

option(SUNSHINE_ENABLE_TRAY "Enable system tray icon." ON)

if(WIN32)
    option(SUNSHINE_USE_STATIC_QT
            "Require static Qt libraries and their static third-party dependencies." ON)
endif()

option(SUNSHINE_SYSTEM_VULKAN_HEADERS "Use system Vulkan headers instead of the build-deps pin." OFF)
option(SUNSHINE_SYSTEM_WAYLAND_PROTOCOLS "Use system Wayland protocols instead of the CPM package." OFF)

option(BOOST_USE_STATIC "Use static boost libraries." ON)

option(CUDA_FAIL_ON_MISSING "Fail the build if CUDA is not found." ON)
option(CUDA_INHERIT_COMPILE_OPTIONS
        "When building CUDA code, inherit compile options from the the main project. You may want to disable this if
        your IDE throws errors about unknown flags after running cmake." ON)

if(UNIX)
    option(SUNSHINE_BUILD_HOMEBREW
            "Enable a Homebrew build." OFF)
    option(SUNSHINE_CONFIGURE_HOMEBREW
            "Configure Homebrew formula. Recommended to use with SUNSHINE_CONFIGURE_ONLY" OFF)
endif()

if(APPLE)
    option(SUNSHINE_CONFIGURE_PORTFILE
            "Configure macOS Portfile. Recommended to use with SUNSHINE_CONFIGURE_ONLY" OFF)
elseif(UNIX)  # Linux
    option(SUNSHINE_BUILD_APPIMAGE
            "Enable an AppImage build." OFF)
    option(SUNSHINE_BUILD_FLATPAK
            "Enable a Flatpak build." OFF)
    option(SUNSHINE_CONFIGURE_PKGBUILD
            "Configure files required for AUR. Recommended to use with SUNSHINE_CONFIGURE_ONLY" OFF)
    option(SUNSHINE_CONFIGURE_APKBUILD
            "Configure files required for an Alpine Linux package. Recommended to use with SUNSHINE_CONFIGURE_ONLY" OFF)
    option(SUNSHINE_CONFIGURE_FLATPAK_MAN
            "Configure manifest file required for Flatpak build. Recommended to use with SUNSHINE_CONFIGURE_ONLY" OFF)

    # Linux capture methods
    option(SUNSHINE_ENABLE_CUDA
            "Enable cuda specific code." ON)
    option(SUNSHINE_ENABLE_DRM
            "Enable KMS grab if available." ON)
    option(SUNSHINE_ENABLE_VAAPI
            "Enable building vaapi specific code." ON)
    option(SUNSHINE_ENABLE_VULKAN
            "Enable Vulkan video encoding." ON)
    option(SUNSHINE_ENABLE_WAYLAND
            "Enable building wayland specific code." ON)
    option(SUNSHINE_ENABLE_X11
            "Enable X11 grab if available." ON)
    option(SUNSHINE_ENABLE_KWIN
            "Enable KWin ScreenCast grab if available" ON)
    option(SUNSHINE_ENABLE_PORTAL
            "Enable XDG portal grab if available" ON)
endif()
