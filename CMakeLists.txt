cmake_minimum_required(VERSION 3.10.2)
project(smartdoorF455 LANGUAGES CXX)
# Default output is bin/ (production location). Override with
#   -DSMARTDOOR_RUNTIME_OUTPUT_DIRECTORY=<dir>
# to build without replacing bin/smartdoorF455 while the service is running.
if(SMARTDOOR_RUNTIME_OUTPUT_DIRECTORY)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${SMARTDOOR_RUNTIME_OUTPUT_DIRECTORY})
else()
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${PROJECT_SOURCE_DIR}/bin)
endif()
enable_testing()
add_subdirectory(src)

find_package(Doxygen)
if(DOXYGEN_FOUND)
    add_custom_target(doc
        COMMAND ${DOXYGEN_EXECUTABLE} ${CMAKE_SOURCE_DIR}/src/doxygen.conf
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        COMMENT "Generating API documentation with Doxygen"
        VERBATIM)
endif()
