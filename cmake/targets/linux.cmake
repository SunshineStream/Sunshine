# linux specific target definitions

if(NOT FREEBSD)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 15)
        # Let g++ use shared libgcc with shared libstdc++ so exceptions use a single unwinder.
        list(APPEND SUNSHINE_EXTERNAL_LIBRARIES stdc++)
    else()
        # Keep both runtimes static for compatibility with older distributions.
        list(APPEND SUNSHINE_EXTERNAL_LIBRARIES -static-libgcc -static-libstdc++)
    endif()
endif()
