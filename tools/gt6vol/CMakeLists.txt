# SPDX-License-Identifier: GPL-2.0-or-later
find_package(ZLIB QUIET)
find_package(Threads REQUIRED)

add_library(gt6vol_lib STATIC
    src/gt6vol_crypto.cpp
    src/gt6vol_zip.cpp
    src/gt6vol_toc.cpp
    src/gt6vol_archive.cpp
    src/gt6vol_vfs.cpp
)
target_include_directories(gt6vol_lib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_features(gt6vol_lib PUBLIC cxx_std_20)
target_link_libraries(gt6vol_lib PUBLIC Threads::Threads)

if(ZLIB_FOUND)
    target_compile_definitions(gt6vol_lib PRIVATE GT6VOL_HAVE_ZLIB=1)
    target_link_libraries(gt6vol_lib PUBLIC ZLIB::ZLIB)
elseif(IOS)
    target_compile_definitions(gt6vol_lib PRIVATE GT6VOL_HAVE_ZLIB=1)
    target_link_libraries(gt6vol_lib PUBLIC z)
endif()

if(MSVC)
    target_compile_options(gt6vol_lib PRIVATE /W4)
else()
    target_compile_options(gt6vol_lib PRIVATE -Wall -Wextra)
endif()

if(NOT IOS)
add_executable(gt6vol src/main.cpp)
target_link_libraries(gt6vol PRIVATE gt6vol_lib)
if(MSVC)
    target_compile_options(gt6vol PRIVATE /W4)
else()
    target_compile_options(gt6vol PRIVATE -Wall -Wextra)
endif()

add_executable(gt6vol_tests
    tests/main.cpp
    tests/test_gt6vol.cpp
)
target_include_directories(gt6vol_tests PRIVATE ${PROJECT_SOURCE_DIR}/third_party/doctest)
target_link_libraries(gt6vol_tests PRIVATE gt6vol_lib)
if(MSVC)
    target_compile_options(gt6vol_tests PRIVATE /W4)
else()
    target_compile_options(gt6vol_tests PRIVATE -Wall -Wextra)
endif()

add_test(NAME gt6vol_tests COMMAND gt6vol_tests)

# Also verify the zero-dependency built-in RFC 1951 deflate/inflate engine directly
# (used automatically on Windows when ZLIB is not installed).
add_executable(gt6vol_builtin_zip_tests
    tests/main.cpp
    tests/test_gt6vol.cpp
    src/gt6vol_crypto.cpp
    src/gt6vol_zip.cpp
    src/gt6vol_toc.cpp
    src/gt6vol_archive.cpp
    src/gt6vol_vfs.cpp
)
target_include_directories(gt6vol_builtin_zip_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${PROJECT_SOURCE_DIR}/third_party/doctest
)
target_compile_features(gt6vol_builtin_zip_tests PRIVATE cxx_std_20)
target_link_libraries(gt6vol_builtin_zip_tests PRIVATE Threads::Threads)
if(MSVC)
    target_compile_options(gt6vol_builtin_zip_tests PRIVATE /W4)
else()
    target_compile_options(gt6vol_builtin_zip_tests PRIVATE -Wall -Wextra)
endif()

add_test(NAME gt6vol_builtin_zip_tests COMMAND gt6vol_builtin_zip_tests)
endif()
