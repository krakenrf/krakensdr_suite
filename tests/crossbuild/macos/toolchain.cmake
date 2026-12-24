# cmake for tests/crossbuild/macos.sh (tools/cmake passes it)
set(CMAKE_SYSTEM_NAME Darwin)
set(CMAKE_SYSTEM_PROCESSOR arm64)
set(CMAKE_C_COMPILER $ENV{KM_BIN}/cc)
set(CMAKE_CXX_COMPILER $ENV{KM_BIN}/c++)
set(CMAKE_AR $ENV{KM_BIN}/ar CACHE FILEPATH "")
set(CMAKE_RANLIB $ENV{KM_BIN}/ranlib CACHE FILEPATH "")
set(CMAKE_INSTALL_NAME_TOOL /bin/true CACHE FILEPATH "")
# liquid-dsp picks its SIMD code by running small programs: what compiles for
# an Apple Silicon Mac runs there
set(CMAKE_CROSSCOMPILING_EMULATOR /bin/true)
