cmake_minimum_required(VERSION 3.20)

project(sunshine_tools)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT DEFINED CMAKE_CUDA_STANDARD)
    set(CMAKE_CUDA_STANDARD 17)
    set(CMAKE_CUDA_STANDARD_REQUIRED ON)
endif()

include_directories(
        "${FFMPEG_INCLUDE_DIRS}"  # this is included only for logging
)

set(TOOL_SOURCES
        "${CMAKE_SOURCE_DIR}/src/logging.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/utf_utils.cpp"
)

add_executable(dxgi-info dxgi.cpp ${TOOL_SOURCES})
target_include_directories(dxgi-info BEFORE PRIVATE "${CMAKE_SOURCE_DIR}")
target_link_libraries(dxgi-info
        ${Boost_LIBRARIES}
        ${CMAKE_THREAD_LIBS_INIT}
        ${FFMPEG_LIBRARIES}  # this is included only for logging
        dxgi
        libdisplaydevice::display_device  # this is included only for logging
        ${PLATFORM_LIBRARIES}
)
target_compile_options(dxgi-info PRIVATE ${SUNSHINE_COMPILE_OPTIONS})

add_executable(audio-info audio.cpp ${TOOL_SOURCES})
target_include_directories(audio-info BEFORE PRIVATE "${CMAKE_SOURCE_DIR}")
target_link_libraries(audio-info
        ${Boost_LIBRARIES}
        ${CMAKE_THREAD_LIBS_INIT}
        ${FFMPEG_LIBRARIES}  # this is included only for logging
        libdisplaydevice::display_device  # this is included only for logging
        ksuser
        ${PLATFORM_LIBRARIES}
)
target_compile_options(audio-info PRIVATE ${SUNSHINE_COMPILE_OPTIONS})

add_executable(sunshinesvc sunshinesvc.cpp)
target_include_directories(sunshinesvc BEFORE PRIVATE "${CMAKE_SOURCE_DIR}")
target_link_libraries(sunshinesvc
        ${CMAKE_THREAD_LIBS_INIT}
        wtsapi32
        ${PLATFORM_LIBRARIES})
target_compile_options(sunshinesvc PRIVATE ${SUNSHINE_COMPILE_OPTIONS})

if(SUNSHINE_ENABLE_WINUHID)
    add_executable(winuhid-test
            winuhid_test.cpp
            "${CMAKE_SOURCE_DIR}/src/platform/windows/winuhid_input.cpp"
            ${TOOL_SOURCES})
    target_link_libraries(winuhid-test
            ${Boost_LIBRARIES}
            ${CMAKE_THREAD_LIBS_INIT}
            ${FFMPEG_LIBRARIES}
            libdisplaydevice::display_device
            ${PLATFORM_LIBRARIES})
    # This target is defined before the platform-wide include directories in
    # windows.cmake are added.  Keep the standalone diagnostic self-contained
    # so it can include Sunshine's public platform headers and WinUHid.h.
    target_include_directories(winuhid-test SYSTEM PRIVATE
            "${CMAKE_SOURCE_DIR}"
            "${CMAKE_BINARY_DIR}/generated"
            "${CMAKE_SOURCE_DIR}/third-party"
            "${CMAKE_SOURCE_DIR}/third-party/moonlight-common-c/enet/include"
            "${CMAKE_SOURCE_DIR}/third-party/moonlight-common-c/nanors"
            "${CMAKE_SOURCE_DIR}/third-party/moonlight-common-c/nanors/deps/obl"
            ${OPENSSL_INCLUDE_DIR}
            ${Opus_INCLUDE_DIR}
            ${Boost_INCLUDE_DIRS})
    target_compile_definitions(winuhid-test PRIVATE ${SUNSHINE_DEFINITIONS})
    target_compile_options(winuhid-test PRIVATE ${SUNSHINE_COMPILE_OPTIONS})

    add_executable(raw-input-diagnostic raw_input_diagnostic.cpp)
    target_link_libraries(raw-input-diagnostic user32)
    target_compile_options(raw-input-diagnostic PRIVATE ${SUNSHINE_COMPILE_OPTIONS})

    if(SUNSHINE_WINUHID_DLL)
        if(NOT EXISTS "${SUNSHINE_WINUHID_DLL}")
            message(FATAL_ERROR "SUNSHINE_WINUHID_DLL does not exist: ${SUNSHINE_WINUHID_DLL}")
        endif()
        foreach(winuhid_target winuhid-test raw-input-diagnostic)
            add_custom_command(TARGET ${winuhid_target} POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E copy_if_different
                            "${SUNSHINE_WINUHID_DLL}"
                            "$<TARGET_FILE_DIR:${winuhid_target}>/WinUHid.dll"
                    VERBATIM)
        endforeach()
    endif()
endif()
