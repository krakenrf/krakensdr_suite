cmake_minimum_required(VERSION 3.16)
project(KrakenSDRDoA VERSION 1.0.0 LANGUAGES CXX C)

# Windows: the Makefile is the build there (MinGW-w64 in MSYS2 - uSockets on
# libuv, the static link, win/win_init.cpp + the manifest, the force-included
# win/posix_compat.h); this file builds the Linux way (epoll, `make -f
# liquid.mk` and the plugins through make, system libraries)
if(WIN32)
    message(FATAL_ERROR "on Windows use the Makefile (build_windows.bat / make in the MSYS2 UCRT64 shell)")
endif()

# Set C++ standard
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Build type
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# Compiler flags
set(CMAKE_CXX_FLAGS "-Wall -Wextra")
set(CMAKE_CXX_FLAGS_DEBUG "-g -O0 -DDEBUG")
set(CMAKE_CXX_FLAGS_RELEASE "-O3 -DNDEBUG")

# Include directories
include_directories(include)

# Find required packages
find_package(PkgConfig REQUIRED)

# FFT: pffft, vendored in external/pffft (plain C, wrapped by
# plugins/sdk/kraken_fft.hpp) - no system FFT library
add_library(pffft STATIC external/pffft/pffft.c external/pffft/pffft_common.c)
target_include_directories(pffft PUBLIC external/pffft)
set_target_properties(pffft PROPERTIES C_STANDARD 99)
target_compile_options(pffft PRIVATE -O3)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64|armv7|arm")
    # without it pffft silently builds its scalar code
    target_compile_definitions(pffft PRIVATE PFFFT_ENABLE_NEON)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "armv7")
        target_compile_options(pffft PRIVATE -mfpu=neon)
    endif()
endif()

# Find OpenSSL
find_package(OpenSSL REQUIRED)

# Find Threads
find_package(Threads REQUIRED)

# Find Eigen3
find_package(Eigen3 REQUIRED)

# Find libuv (required for uSockets)
pkg_check_modules(LIBUV libuv)
if(NOT LIBUV_FOUND)
    message(STATUS "libuv not found, will install as dependency")
endif()

# liquid-dsp: built from source as a STATIC library without FFTW / libfec
# (Debian's libliquid1 links both) by liquid.mk - the recipe the Makefiles
# use (pinned commit, fetched into liquid-dsp/). Runs every build; a no-op
# once built
set(LIQUID_BUILD_DIR ${CMAKE_CURRENT_SOURCE_DIR}/liquid-dsp/build-kraken)
set(LIQUID_LIB ${LIQUID_BUILD_DIR}/libliquid.a)
set(LIQUID_INCLUDE ${LIQUID_BUILD_DIR}/include)
add_custom_target(liquid_build ALL
    COMMAND make -f liquid.mk liquid
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    BYPRODUCTS ${LIQUID_LIB}
    COMMENT "liquid-dsp (static, without FFTW / libfec)"
)

# libdatachannel (WebRTC data channels, static): rtc.mk, the same way. Its
# pinned commit names the build folder
file(STRINGS rtc.mk RTC_COMMIT REGEX "^RTC_COMMIT")
string(REGEX REPLACE ".*= *" "" RTC_COMMIT "${RTC_COMMIT}")
set(RTC_BUILD_DIR ${CMAKE_CURRENT_SOURCE_DIR}/libdatachannel/build-${RTC_COMMIT}-2)
set(RTC_LIBS ${RTC_BUILD_DIR}/libkrakenrtc.a ${RTC_BUILD_DIR}/libjuice.a ${RTC_BUILD_DIR}/libusrsctp.a)
add_custom_target(rtc_build ALL
    COMMAND make -f rtc.mk rtc
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    BYPRODUCTS ${RTC_LIBS}
    COMMENT "libdatachannel (static)"
)

# Try to find uWebSockets first
find_path(UWS_INCLUDE uWS/App.h PATHS /usr/local/include /usr/include)
find_library(UWS_LIB uWS PATHS /usr/local/lib /usr/lib)

# If not found, build it automatically
if(NOT UWS_INCLUDE OR NOT UWS_LIB)
    message(STATUS "uWebSockets not found locally, downloading and building...")
    
    include(FetchContent)
    
    # Download uWebSockets
    FetchContent_Declare(
        uwebsockets
        GIT_REPOSITORY https://github.com/uNetworking/uWebSockets.git
        GIT_TAG v20.62.0
        GIT_SHALLOW TRUE
    )
    
    FetchContent_MakeAvailable(uwebsockets)
    
    set(UWS_SOURCE_DIR ${uwebsockets_SOURCE_DIR})
    set(UWS_INCLUDE ${UWS_SOURCE_DIR}/src)
    
    # Build uSockets dependency (this is what actually needs to be compiled)
    file(GLOB_RECURSE USOCKETS_SOURCES 
        "${UWS_SOURCE_DIR}/uSockets/src/*.c"
    )
    
    # Filter out platform-specific files we don't need
    list(FILTER USOCKETS_SOURCES EXCLUDE REGEX ".*/(win32|darwin)/.*")
    
    # Debug: Print found sources
    message(STATUS "Found uSockets sources: ${USOCKETS_SOURCES}")
    
    if(NOT USOCKETS_SOURCES)
        message(FATAL_ERROR "No uSockets source files found in ${UWS_SOURCE_DIR}/uSockets/src/")
    endif()
    
    add_library(uSockets STATIC ${USOCKETS_SOURCES})
    
    # Explicitly set the language
    set_target_properties(uSockets PROPERTIES LINKER_LANGUAGE C)
    
    target_include_directories(uSockets PUBLIC 
        ${UWS_SOURCE_DIR}/uSockets/src
    )
    
    # Add required compile definitions for uSockets
    target_compile_definitions(uSockets PRIVATE
        LIBUS_USE_EPOLL=1
        LIBUS_USE_LIBUV=1
        LIBUS_USE_OPENSSL=1
    )
    
    # Link required libraries for uSockets
    if(LIBUV_FOUND)
        target_link_libraries(uSockets PRIVATE ${LIBUV_LIBRARIES})
        target_include_directories(uSockets PRIVATE ${LIBUV_INCLUDE_DIRS})
    endif()
    
    # uWebSockets is header-only, so we create an interface library
    add_library(uWS INTERFACE)
    
    target_include_directories(uWS INTERFACE 
        ${UWS_SOURCE_DIR}/src
        ${UWS_SOURCE_DIR}/uSockets/src
    )
    
    # Link uSockets to the interface library
    target_link_libraries(uWS INTERFACE uSockets)
    
    # Set variables for later use
    set(UWS_LIB uWS)
    
    message(STATUS "uWebSockets will be built from source")
else()
    message(STATUS "Found uWebSockets: ${UWS_LIB}")
endif()

# Source files
file(GLOB_RECURSE SIGNAL_PROCESSING_SOURCES "src/signal_processing/*.cpp")
file(GLOB_RECURSE NETWORKING_SOURCES "src/networking/*.cpp")
file(GLOB_RECURSE UTILS_SOURCES "src/utils/*.cpp")
file(GLOB_RECURSE DIGITAL_SOURCES "src/digital/*.cpp")
# signal classifier core (std + pffft only)
file(GLOB_RECURSE SIGCLASS_SOURCES "src/sigclass/*.cpp")
file(GLOB APP_SOURCES "src/*.cpp")

# All source files
set(ALL_SOURCES
    ${SIGNAL_PROCESSING_SOURCES}
    ${NETWORKING_SOURCES}
    ${DIGITAL_SOURCES}
    ${SIGCLASS_SOURCES}
    ${UTILS_SOURCES}
    ${APP_SOURCES}
)

# Create executable
add_executable(${PROJECT_NAME} ${ALL_SOURCES})
add_dependencies(${PROJECT_NAME} liquid_build rtc_build)
# the only file that sees libdatachannel's headers
set_source_files_properties(src/networking/rtc_link.cpp PROPERTIES
    COMPILE_OPTIONS "-isystem;${CMAKE_CURRENT_SOURCE_DIR}/libdatachannel/include"
    COMPILE_DEFINITIONS "RTC_STATIC;RTC_ENABLE_WEBSOCKET=0;RTC_ENABLE_MEDIA=0"
    OBJECT_DEPENDS ${RTC_BUILD_DIR}/libkrakenrtc.a)

# Include directories
target_include_directories(${PROJECT_NAME} PRIVATE
    include
    plugins/sdk
    ${UWS_INCLUDE}
)
# SYSTEM: liquid.h warns about its own deprecated objects otherwise
target_include_directories(${PROJECT_NAME} SYSTEM PRIVATE ${LIQUID_INCLUDE})

# Link libraries
target_link_libraries(${PROJECT_NAME}
    pffft
    ${LIQUID_LIB}
    ${RTC_LIBS}
    ${UWS_LIB}
    OpenSSL::SSL
    OpenSSL::Crypto
    Threads::Threads
    Eigen3::Eigen
    z
    sqlite3
)
# shm_open (src/utils/iq_shm.cpp) is in librt before glibc 2.34
if(UNIX AND NOT APPLE)
    target_link_libraries(${PROJECT_NAME} rt)
endif()

# Install target
install(TARGETS ${PROJECT_NAME}
    RUNTIME DESTINATION bin
)

# Print configuration summary
message(STATUS "")
message(STATUS "KrakenSDR DoA Configuration Summary:")
message(STATUS "  Version: ${PROJECT_VERSION}")
message(STATUS "  Build type: ${CMAKE_BUILD_TYPE}")
message(STATUS "  C++ standard: ${CMAKE_CXX_STANDARD}")
message(STATUS "  Install prefix: ${CMAKE_INSTALL_PREFIX}")
message(STATUS "")
message(STATUS "Dependencies found:")
message(STATUS "  FFT: pffft (vendored, external/pffft)")
message(STATUS "  OpenSSL: ${OPENSSL_FOUND}")
message(STATUS "  Eigen3: ${Eigen3_FOUND}")
message(STATUS "  liquid-dsp: ${LIQUID_LIB} (built from source by liquid.mk)")
message(STATUS "  uWebSockets: ${UWS_LIB}")
message(STATUS "")

# Custom target for dependencies
add_custom_target(deps
    COMMAND sudo apt-get update
    COMMAND sudo apt-get install -y build-essential cmake pkg-config
    COMMAND sudo apt-get install -y libeigen3-dev
    COMMAND sudo apt-get install -y libssl-dev libz-dev libuv1-dev
    COMMENT "Installing system dependencies (Ubuntu/Debian)"
)

# Custom target for uWebSockets installation
add_custom_target(install-uws
    COMMAND git clone --recursive https://github.com/uNetworking/uWebSockets /tmp/uWebSockets || true
    COMMAND cd /tmp/uWebSockets && make && sudo make install
    COMMENT "Installing uWebSockets manually"
)
# Decoder plugins (plugins/<id>/ -> plugins/<id>/build/decoder, see
# plugins/SDK.md): separate executables built by their own Makefile, in the
# source tree where kraken_doa (run from this directory) finds them
add_custom_target(plugins ALL
    COMMAND make -C ${CMAKE_CURRENT_SOURCE_DIR}/plugins -f Makefile
    COMMENT "Building decoder plugins"
)
add_dependencies(plugins liquid_build)
