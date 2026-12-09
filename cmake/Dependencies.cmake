include(FetchContent)

# Declare other dependencies
FetchContent_Declare(
    clap
    GIT_REPOSITORY https://github.com/free-audio/clap.git
    # Pinned to commit as of 2026-02-03 to avoid upstream breakage
    GIT_TAG 29ffcc273be7c7c651f6c9953b99e69700e2387a
    FIND_PACKAGE_ARGS NAMES clap
)

FetchContent_Declare(
    clap-wrapper
    GIT_REPOSITORY https://github.com/free-audio/clap-wrapper
    # v0.18.0: AU bus-format fixes, VST3 multi-channel speaker layouts and
    # upstream MIDI output support.
    GIT_TAG c3a2531a5e66572b4246fc64271e2103d0de37bb
    FIND_PACKAGE_ARGS NAMES clap-wrapper
)

FetchContent_Declare(
    clap-helpers
    GIT_REPOSITORY https://github.com/free-audio/clap-helpers.git
    # Pinned to CLAP 1.2.6 — compatible with the pinned CLAP 1.2.7 headers.
    # Do not use GIT_TAG main; clap-helpers main has moved past the CLAP
    # version pinned here, causing unknown-type build errors.
    GIT_TAG 58ab81b
    FIND_PACKAGE_ARGS NAMES clap-helpers
)

FetchContent_Declare(
    json
    GIT_REPOSITORY https://github.com/nlohmann/json.git
    GIT_TAG master
)

FetchContent_Declare(
    choc
    GIT_REPOSITORY https://github.com/Tracktion/choc
    GIT_TAG ae4c54d22b53a599222c1dfaa4b4007d0ec310c7
    FIND_PACKAGE_ARGS NAMES choc
)

FetchContent_Declare(
    aurora
    GIT_REPOSITORY https://github.com/vlazzarini/aurora.git
    GIT_TAG main  
)

FetchContent_Declare(
    cppcodec
    GIT_REPOSITORY https://github.com/tplgy/cppcodec.git
    GIT_TAG        master
)

FetchContent_Declare(
    readerwriterqueue
    GIT_REPOSITORY https://github.com/rorywalsh/readerwriterqueue.git
    GIT_TAG ab2082837bda45e8a1a2d6934b211212ae3e2d1b
)

if(LATTICE_ENABLE_ARA)
    FetchContent_Declare(
        ara_sdk
        GIT_REPOSITORY https://github.com/Celemony/ARA_SDK.git
        GIT_TAG main
    )
    FetchContent_MakeAvailable(ara_sdk)
    if(NOT LATTICE_ARA_SDK_DIR AND EXISTS "${ara_sdk_SOURCE_DIR}/ARA_API")
        set(LATTICE_ARA_SDK_DIR "${ara_sdk_SOURCE_DIR}" CACHE PATH "Path to ARA SDK root containing ARA_API" FORCE)
    endif()
endif()

# Make all dependencies available except aurora
FetchContent_MakeAvailable(clap clap-helpers clap-wrapper choc json cppcodec readerwriterqueue)

# Enable OLD behavior for FetchContent_Populate to silence the warning
cmake_policy(SET CMP0169 OLD)

# Fetch aurora but do not add it to the build
FetchContent_GetProperties(aurora)
if(NOT aurora_POPULATED)
    FetchContent_Populate(aurora)
    # Do NOT call add_subdirectory for aurora
endif()

# Reset policy to default (optional, but good practice)
cmake_policy(SET CMP0169 NEW)
