cmake_minimum_required(VERSION 3.24)
project(lz4_cpp LANGUAGES C CXX)

include(FetchContent)
# As a subproject lz4 builds only its static library (target lz4_static): no DLL, no command-line
# tool, no install rules (LZ4_BUNDLED_MODE in its CMakeLists.txt).
FetchContent_Declare(lz4
    GIT_REPOSITORY https://github.com/lz4/lz4.git
    GIT_TAG        v1.12.0 # .github/upstream-check.sh reads and bumps this line
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  build/cmake
)
FetchContent_MakeAvailable(lz4)

# C++17 stand-ins for std::expected and std::span (header-only; the header picks std:: when it can).
# SOURCE_SUBDIR points nowhere on purpose: we only need their headers, not their CMake projects.
FetchContent_Declare(tl_expected
    GIT_REPOSITORY https://github.com/TartanLlama/expected.git
    GIT_TAG        v1.3.1
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none)
FetchContent_Declare(span_lite
    GIT_REPOSITORY https://github.com/martinmoene/span-lite.git
    GIT_TAG        v0.11.0
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none)
FetchContent_MakeAvailable(tl_expected span_lite)

include(GNUInstallDirs)
add_library(lz4_cpp INTERFACE)
add_library(lz4_cpp::lz4_cpp ALIAS lz4_cpp) # same name as after find_package
target_include_directories(lz4_cpp INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${tl_expected_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${span_lite_SOURCE_DIR}/include>
    # lz4_cpp/ first: our lz4.h and stand-ins win over other copies in the same prefix
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/lz4_cpp>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(lz4_cpp INTERFACE lz4_static)
target_compile_features(lz4_cpp INTERFACE cxx_std_17)

# cmake --install, then find_package(lz4_cpp CONFIG) + lz4_cpp::lz4_cpp.
install(FILES include/lz4.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
# lz4's headers, liblz4 and the stand-ins in subdirectories, so they never overwrite another
# package's copy of the same files (a system lz4 installs lz4.h and liblz4 too).
install(FILES ${lz4_SOURCE_DIR}/lib/lz4.h ${lz4_SOURCE_DIR}/lib/lz4frame.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/lz4_cpp)
install(FILES ${tl_expected_SOURCE_DIR}/include/tl/expected.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/lz4_cpp/tl)
install(FILES ${span_lite_SOURCE_DIR}/include/nonstd/span.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/lz4_cpp/nonstd)
install(TARGETS lz4_cpp lz4_static EXPORT lz4_cpp-targets ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}/lz4_cpp)
install(EXPORT lz4_cpp-targets NAMESPACE lz4_cpp:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/lz4_cpp)
install(FILES cmake/lz4_cpp-config.cmake DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/lz4_cpp)

enable_testing()
add_executable(lz4_test test/lz4_test.cpp)
target_link_libraries(lz4_test PRIVATE lz4_cpp)
add_test(NAME lz4_test COMMAND lz4_test)
