##
# @file CMakeLists.txt
#
# @brief Main CMake configuration file for project smartdoorF455
# @details
# This CMakeLists.txt sets up the build environment for the smartdoorF455 application.
# It specifies the minimum required CMake version, the C++ standard to be used,
# and includes several external dependencies using FetchContent and ExternalProject_Add.
# The external dependencies included are:
# - OpenCV for computer vision tasks
# - OpenSSL for encryption and TLS support
# - mosquitto for MQTT communication
# - libcurl for the weather forecast
# - Boost libraries for threading and chrono functionalities
# via FetchContent:
# - tomlplusplus for TOML parsing from https://github.com/marzer/tomlplusplus
# - WiringPi for GPIO access from https://github.com/WiringPi/WiringPi
# - RealSenseID for Intel RealSense ID SDK from https://github.com/IntelRealSense/RealSenseID.git
# - tgbot-cpp for Telegram Bot API from https://github.com/DoclerLabs/tgbot-cpp
# - PeriodicExecutor for periodic task execution from https://github.com/joergwall/PeriodicExecutor.git
# via ExternalProject_Add, because no CMakeLists.txt is provided and has to be built via Makefile:
# - rpi-rgb-led-matrix for LED matrix control from https://github.com/hzeller/rpi-rgb-led-matrix
#
# @author Joerg Wallmersperger
#
##
cmake_minimum_required(VERSION 3.10.2)

# C++17 and above
if(NOT CMAKE_CXX_STANDARD)
    set(CMAKE_CXX_STANDARD 17)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
endif()
set(EXE_NAME smartdoorF455)
add_executable(${EXE_NAME}
    main.cpp
    application.cpp
    config.cpp
    matrix_display.cpp
    gif_animation.cpp
    solar.cpp
    weather.cpp
    weather_view.cpp
)


if (CMAKE_VERSION VERSION_GREATER_EQUAL "3.24.0")
	# set the timestamps of extracted contents to the time of extraction when using FetchContent()
	# in order to avoid DOWNLOAD_EXTRACT_TIMESTAMP warning
    cmake_policy(SET CMP0135 NEW)
endif()

# Fix the CMP0167 warning from tgbot-cpp's old FindBoost usage
cmake_policy(SET CMP0167 NEW)

# --- Find System Dependencies First ---

# Find OpenCV and define targets for core, videoio, and imgcodecs
find_package(OpenCV REQUIRED COMPONENTS core videoio imgcodecs)

# GraphicsMagick++ decodes animated GIFs (coalesced frames, per-frame delays) for the LED matrix feedback.
find_path(GM_INCLUDE_DIR NAMES GraphicsMagick/Magick++.h PATHS /usr/include /usr/include/GraphicsMagick /usr/local/include REQUIRED)
find_library(GM_LIBRARY NAMES GraphicsMagick++-q16 GraphicsMagick++ PATHS /usr/lib /usr/lib/aarch64-linux-gnu /usr/local/lib REQUIRED)
find_library(GMCORE_LIBRARY NAMES GraphicsMagick-q16 GraphicsMagick PATHS /usr/lib /usr/lib/aarch64-linux-gnu /usr/local/lib REQUIRED)
message(STATUS "GraphicsMagick++: ${GM_LIBRARY} (includes ${GM_INCLUDE_DIR})")

# Find OpenSSL for encryption/TLS
find_package(OpenSSL REQUIRED)

# Find libcurl, used to download the weather forecast (and by tgbot-cpp)
find_package(CURL REQUIRED)

# Find mosquitto (typically a system library on Linux/RPi)
# We use find_library as mosquitto may not provide a config file for find_package
find_library(MOSQUITTO_LIB NAMES mosquitto PATHS /usr/lib /usr/lib/aarch64-linux-gnu /usr/local/lib /usr/local/lib/aarch64-linux-gnu REQUIRED)

# Locate Boost includes and libraries (thread, chrono)
find_path(BOOST_INCLUDE_DIR NAMES boost/version.hpp PATHS /usr/include /usr/include/aarch64-linux-gnu /usr/local/include /usr/local/include/aarch64-linux-gnu REQUIRED)
find_library(BOOST_THREAD_LIB NAMES boost_thread boost_thread-mt PATHS /usr/lib /usr/lib/aarch64-linux-gnu /usr/local/lib /usr/local/lib/aarch64-linux-gnu REQUIRED)
find_library(BOOST_CHRONO_LIB NAMES boost_chrono boost_chrono-mt PATHS /usr/lib /usr/lib/aarch64-linux-gnu /usr/local/lib /usr/local/lib/aarch64-linux-gnu REQUIRED)

target_include_directories(${EXE_NAME} PRIVATE ${BOOST_INCLUDE_DIR} ${GM_INCLUDE_DIR} /usr/include/GraphicsMagick)

# Prefer system WiringPi (library + header) so headers and .so always match.
find_library(WIRINGPI_LIB NAMES wiringPi PATHS /lib /usr/lib /usr/lib/aarch64-linux-gnu /usr/local/lib /usr/local/lib/aarch64-linux-gnu)
find_path(WIRINGPI_INCLUDE_DIR NAMES wiringPi.h PATHS /usr/include /usr/local/include)


# --- FetchContent Dependencies ---
# FetchContent to manage external dependencies
# see https://cmake.org/cmake/help/latest/module/FetchContent.html
# put them in external/ subfolder
include(FetchContent)
set(FETCHCONTENT_BASE_DIR ${CMAKE_SOURCE_DIR}/external)
# include PeriodicExecutor via FetchContent
# git ls-remote --tags https://github.com/joergwall/PeriodicExecutor.git
FetchContent_Declare(
  PeriodicExecutor
  GIT_REPOSITORY https://github.com/joergwall/PeriodicExecutor.git
  GIT_TAG 8341ed089f8db60c9142887271117f190acd5880
)

# include RealSenseID via FetchContent
# git ls-remote --tags https://github.com/IntelRealSense/RealSenseID.git
FetchContent_Declare(
  RealSenseID
  GIT_REPOSITORY https://github.com/IntelRealSense/RealSenseID
  GIT_TAG f038ef9e9e7c274748e503ebafc6fde21df8ec0f #v1.3.1, May 22nd 2025
)
# include tgbot-cpp via FetchContent
# git ls-remote --tags https://github.com/reo7sp/tgbot-cpp.git
FetchContent_Declare(
  tgbotcpp
  GIT_REPOSITORY https://github.com/reo7sp/tgbot-cpp
  GIT_TAG f52c0b841550a74045e37c9d17a2011c355a08df # v1.9.1,
)
# include tomlplusplus via FetchContent
# git ls-remote --tags https://github.com/marzer/tomlplusplus.git
FetchContent_Declare(
    tomlplusplus
    GIT_REPOSITORY https://github.com/marzer/tomlplusplus.git
    GIT_TAG 30172438cee64926dc41fdd9c11fb3ba5b2ba9de # v3.4.0
)

# Only fall back to FetchContent WiringPi (pinned to v3.16) when system WiringPi is absent.
if(WIRINGPI_LIB AND WIRINGPI_INCLUDE_DIR)
  message(STATUS "Using system WiringPi: ${WIRINGPI_LIB} (headers ${WIRINGPI_INCLUDE_DIR})")
  set(USE_SYSTEM_WIRINGPI TRUE)
else()
  message(STATUS "System WiringPi not found; fetching WiringPi v3.16 via FetchContent")
  set(USE_SYSTEM_WIRINGPI FALSE)
  FetchContent_Declare(
    WiringPi
    GIT_REPOSITORY https://github.com/WiringPi/WiringPi.git
    GIT_TAG b2af17eea92238fa99dae5bf174b3cdf81b78656 # v3.16
  )
endif()

# Populate dependencies that provide a CMakeLists.txt
FetchContent_MakeAvailable(PeriodicExecutor RealSenseID tgbotcpp tomlplusplus)
if(NOT USE_SYSTEM_WIRINGPI)
  FetchContent_MakeAvailable(WiringPi)
  set(WIRINGPI_INCLUDE_DIR "${WiringPi_SOURCE_DIR}/wiringPi")
endif()

# --- rpi-rgb-led-matrix via ExternalProject_Add ---
# Use ExternalProject_Add because it has no CMakeLists.txt and must be built via Makefile.
include(ExternalProject)

# Define variables for rpi-rgb-led-matrix source and binary directories
set(RPI_RGB_LED_MATRIX_REPO "https://github.com/hzeller/rpi-rgb-led-matrix.git")
set(RPI_RGB_LED_MATRIX_TAG "5bc51c38522523927aa09264ca21fe67c809b9f3") # master, December 2026
# Steady LED brightness when the CPU clock changes (Pi 4); see the text in the patch.
# When changing the tag, check whether the patch is still needed.
set(RPI_RGB_LED_MATRIX_PATCH "${CMAKE_SOURCE_DIR}/patches/rpi-rgb-led-matrix-pi4-generic-timer.patch")
set(RPI_RGB_LED_MATRIX_SOURCE_DIR "${CMAKE_BINARY_DIR}/external/rpi-rgb-led-matrix-src")
set(RPI_RGB_LED_MATRIX_BINARY_DIR "${CMAKE_BINARY_DIR}/external/rpi-rgb-led-matrix-build")

message(STATUS "Building rpi-rgb-led-matrix from ${RPI_RGB_LED_MATRIX_SOURCE_DIR} via ExternalProject_Add")

ExternalProject_Add(rpi_rgbmatrix_ep
    # Clone the repository
    GIT_REPOSITORY ${RPI_RGB_LED_MATRIX_REPO}
    GIT_TAG ${RPI_RGB_LED_MATRIX_TAG}
    # Specify directories
    SOURCE_DIR  ${RPI_RGB_LED_MATRIX_SOURCE_DIR}
    BINARY_DIR  ${RPI_RGB_LED_MATRIX_BINARY_DIR}
    # Disable steps not needed
    UPDATE_COMMAND ""
    # Runs again when the tag or the patch changes. The checkout also brings an existing build
    # directory to the pinned version, which CMake does not do with an empty UPDATE_COMMAND.
    PATCH_COMMAND git fetch --quiet origin ${RPI_RGB_LED_MATRIX_TAG}
          COMMAND git checkout --quiet --force ${RPI_RGB_LED_MATRIX_TAG}
          COMMAND make -C lib clean
          COMMAND git apply "${RPI_RGB_LED_MATRIX_PATCH}"
    CONFIGURE_COMMAND ""            # upstream project uses Makefile
    INSTALL_COMMAND ""              # leave install empty; we will link directly against produced lib
    # Build using its Makefile
    BUILD_COMMAND make -C ${RPI_RGB_LED_MATRIX_SOURCE_DIR} # Use -C to ensure make is run in the source dir
    # Required to generate the lib/ directory within the source directory
    BUILD_BYPRODUCTS
      "${RPI_RGB_LED_MATRIX_SOURCE_DIR}/lib/librgbmatrix.a"
      "${RPI_RGB_LED_MATRIX_SOURCE_DIR}/lib/librgbmatrix.so"
)
ExternalProject_Add_StepDependencies(rpi_rgbmatrix_ep patch "${RPI_RGB_LED_MATRIX_PATCH}")

# --- IMPORTED Library Target for linking ---

# Path to the expected static library produced by the Makefile (as it builds in the source directory)
set(RGBMATRIX_EXPECTED_LIB "${RPI_RGB_LED_MATRIX_SOURCE_DIR}/lib/librgbmatrix.a")

# Create an IMPORTED library target that will be available for linking.
# We remove INTERFACE_INCLUDE_DIRECTORIES here to fix the "non-existent path" error.
add_library(rgbmatrix_external UNKNOWN IMPORTED GLOBAL)
set_target_properties(rgbmatrix_external PROPERTIES
    IMPORTED_LOCATION "${RGBMATRIX_EXPECTED_LIB}"
)

# Ensure main executable is built after the external project
add_dependencies(${EXE_NAME} rpi_rgbmatrix_ep)

add_custom_command(TARGET ${EXE_NAME} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_SOURCE_DIR}/fonts"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${RPI_RGB_LED_MATRIX_SOURCE_DIR}/fonts/4x6.bdf"
        "${CMAKE_SOURCE_DIR}/fonts/4x6.bdf"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${RPI_RGB_LED_MATRIX_SOURCE_DIR}/fonts/6x12.bdf"
        "${CMAKE_SOURCE_DIR}/fonts/6x12.bdf"
)

set(RGBMATRIX_FINAL rgbmatrix_external) # Define the link target name

# ---

# Add necessary include directories. We explicitly add rpi-rgb-led-matrix/include
# using its source directory path, as this is the only way to propagate its include path
# since we can't use INTERFACE_INCLUDE_DIRECTORIES on the IMPORTED target.
target_include_directories(${EXE_NAME} SYSTEM PRIVATE
    "/usr/include/opencv4/" # OpenCV system header path
    "${PeriodicExecutor_SOURCE_DIR}/include"
    "${tomlplusplus_SOURCE_DIR}/include"
    "${tomlplusplus_SOURCE_DIR}/single_include"
    "${tgbotcpp_SOURCE_DIR}/include"
    "${RealSenseID_SOURCE_DIR}/include"
    "${WIRINGPI_INCLUDE_DIR}"
    # Include the rpi-rgb-led-matrix headers using the source directory path
    "${RPI_RGB_LED_MATRIX_SOURCE_DIR}/include"
)

# ignore BOOST deprecated headers warnings introduced with TgBot and boost 1.76
add_definitions("-DBOOST_ALLOW_DEPRECATED_HEADERS")
# tgbot-cpp only declares TgBot::CurlHttpClient when HAVE_CURL is defined; the library was built with libcurl.
target_compile_definitions(smartdoorF455 PRIVATE HAVE_CURL)
add_definitions("-DBOOST_BIND_GLOBAL_PLACEHOLDERS")
# link tomlplusplus via its imported target provided by FetchContent and then other libraries;
# link to the imported rgbmatrix_external target.
target_link_libraries(${EXE_NAME} PRIVATE
    tomlplusplus::tomlplusplus
    rsid
  ${WIRINGPI_LIB}
    ${RGBMATRIX_FINAL} # Link to the IMPORTED target created by ExternalProject_Add
    TgBot
  ${MOSQUITTO_LIB}
    OpenSSL::SSL 
    OpenSSL::Crypto
    CURL::libcurl
  ${OpenCV_LIBS}
    ${BOOST_THREAD_LIB}
    ${BOOST_CHRONO_LIB}
    ${GM_LIBRARY}
    ${GMCORE_LIBRARY}
)

target_compile_options(${EXE_NAME} PRIVATE -Wall -Wextra)

# Installation, normally started by install.sh. The component keeps the install rules of the
# fetched dependencies out of the target system. librsid.so goes to a private directory, so
# another version in <prefix>/lib is neither used nor overwritten.
set_target_properties(${EXE_NAME} PROPERTIES INSTALL_RPATH "$ORIGIN/../lib/${EXE_NAME}")
install(TARGETS ${EXE_NAME} RUNTIME DESTINATION bin COMPONENT ${EXE_NAME})
install(TARGETS rsid LIBRARY DESTINATION lib/${EXE_NAME} COMPONENT ${EXE_NAME})
install(DIRECTORY ${CMAKE_SOURCE_DIR}/gif ${CMAKE_SOURCE_DIR}/fonts
    DESTINATION share/${EXE_NAME} COMPONENT ${EXE_NAME}
    FILES_MATCHING PATTERN "*.gif" PATTERN "*.bdf")
install(FILES ${CMAKE_SOURCE_DIR}/bin/config.toml.example
    DESTINATION share/${EXE_NAME} COMPONENT ${EXE_NAME})
install(FILES ${CMAKE_SOURCE_DIR}/systemd/${EXE_NAME}.service
    DESTINATION lib/systemd/system COMPONENT ${EXE_NAME})

# --- Lightweight CTest unit tests ---
add_executable(smartdoorF455_unit_tests
    ${CMAKE_SOURCE_DIR}/tests/unit_tests.cpp
    solar.cpp
    config.cpp
    weather.cpp
    weather_view.cpp
)
add_dependencies(smartdoorF455_unit_tests rpi_rgbmatrix_ep)
target_include_directories(smartdoorF455_unit_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${tomlplusplus_SOURCE_DIR}/include"
    "${tomlplusplus_SOURCE_DIR}/single_include"
    "${RealSenseID_SOURCE_DIR}/include"
    "${RPI_RGB_LED_MATRIX_SOURCE_DIR}/include"
    ${BOOST_INCLUDE_DIR}
)
target_link_libraries(smartdoorF455_unit_tests PRIVATE
    tomlplusplus::tomlplusplus
    rsid
    ${RGBMATRIX_FINAL}
    CURL::libcurl
)
target_compile_options(smartdoorF455_unit_tests PRIVATE -Wall -Wextra)
add_test(NAME smartdoorF455_unit_tests COMMAND smartdoorF455_unit_tests WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})