cmake_minimum_required(VERSION 3.24)
project(skink_agent VERSION 0.2.0 LANGUAGES C CXX)

option(BUILD_TESTING "Build agent tests" OFF)
include(cmake/Dependencies.cmake)
add_subdirectory(src)
include(cmake/Install.cmake)

if(BUILD_TESTING)
  enable_testing()
  add_subdirectory(tests)
endif()
