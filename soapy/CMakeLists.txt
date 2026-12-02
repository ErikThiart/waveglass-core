# SoapySDR module for libmsi2500.
#   cmake -S soapy -B build-soapy && cmake --build build-soapy && sudo cmake --install build-soapy
# The driver sources are compiled into the module, so nothing else needs installing.
cmake_minimum_required(VERSION 3.10)
project(SoapyMSi2500 CXX C)

find_package(SoapySDR "0.8" CONFIG REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBUSB REQUIRED IMPORTED_TARGET libusb-1.0)
find_package(Threads REQUIRED)

set(DRIVER ${CMAKE_CURRENT_SOURCE_DIR}/..)
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 11)

# The driver as its own static library, so the module helper's C++ warning
# flags don't reach the C sources.
add_library(msi2500_static STATIC ${DRIVER}/src/core.c ${DRIVER}/src/msi2500.c ${DRIVER}/src/dsp.c)
set_target_properties(msi2500_static PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(msi2500_static PUBLIC ${DRIVER}/include PRIVATE ${DRIVER}/src)
target_link_libraries(msi2500_static PUBLIC PkgConfig::LIBUSB Threads::Threads m)
if(APPLE)
    target_link_libraries(msi2500_static PUBLIC "-framework Accelerate")
endif()

SOAPY_SDR_MODULE_UTIL(
    TARGET msi2500Support
    SOURCES SoapyMSi2500.cpp
    LIBRARIES msi2500_static
)
