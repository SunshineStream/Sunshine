cmake_minimum_required(VERSION 3.24)
project(SunshineSetup LANGUAGES CXX)

# Burn loads the same x86 DLL on AMD64 and ARM64.
add_library(SunshineSetup SHARED setup.cpp setup.def)
set_target_properties(SunshineSetup PROPERTIES
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
)

include(FetchContent)

# Add the native callback headers from a hash-pinned WiX NuGet package.
function(add_wix_headers name package sha256)
    set(version 4.0.6)
    set(base "https://api.nuget.org/v3-flatcontainer/${package}/${version}")
    FetchContent_Declare(${name}
            URL "${base}/${package}.${version}.nupkg"
            URL_HASH "SHA256=${sha256}"
    )
    FetchContent_MakeAvailable(${name})
    target_include_directories(SunshineSetup SYSTEM PRIVATE
            "${${name}_SOURCE_DIR}/build/native/include"
    )
endfunction()

add_wix_headers(bal wixtoolset.balutil
        86c263990274f6f3340132cf355316d55385ca53ac16533977d9de85d1e4c8a5
)
add_wix_headers(burn wixtoolset.bootstrappercore.native
        b2efc209abe6e22a9278008dc2d3b36a06872b5d37f1d95e6dce7374d21056d2
)
