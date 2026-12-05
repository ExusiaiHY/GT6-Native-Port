# SPDX-License-Identifier: GPL-2.0-or-later
# CMake cross-compilation toolchain for iOS / iPadOS arm64 (iPhone 17 Pro Max, iPad Pro M2+).
# Uses Xcode.app's clang/clang++ and iPhoneOS.sdk directly without requiring xcodebuild.

set(CMAKE_SYSTEM_NAME iOS)
set(CMAKE_SYSTEM_PROCESSOR arm64)
set(CMAKE_OSX_ARCHITECTURES arm64)
set(CMAKE_OSX_DEPLOYMENT_TARGET "17.0" CACHE STRING "Minimum iOS deployment target (16.4+ required for Metal BC1/BC2/BC3)")

set(_XCODE_DEV "/Applications/Xcode.app/Contents/Developer")
if(DEFINED ENV{DEVELOPER_DIR} AND EXISTS "$ENV{DEVELOPER_DIR}/Platforms/iPhoneOS.platform")
    set(_XCODE_DEV "$ENV{DEVELOPER_DIR}")
endif()

set(_IOS_TOOLCHAIN "${_XCODE_DEV}/Toolchains/XcodeDefault.xctoolchain/usr/bin")
set(_IOS_SDK "${_XCODE_DEV}/Platforms/iPhoneOS.platform/Developer/SDKs/iPhoneOS.sdk")
if(NOT EXISTS "${_IOS_SDK}")
    message(FATAL_ERROR "iPhoneOS.sdk not found at ${_IOS_SDK}. Install Xcode.app.")
endif()

set(CMAKE_OSX_SYSROOT "${_IOS_SDK}" CACHE PATH "iPhoneOS SDK path" FORCE)
set(CMAKE_C_COMPILER   "${_IOS_TOOLCHAIN}/clang")
set(CMAKE_CXX_COMPILER "${_IOS_TOOLCHAIN}/clang++")
set(CMAKE_OBJC_COMPILER "${_IOS_TOOLCHAIN}/clang")
set(CMAKE_OBJCXX_COMPILER "${_IOS_TOOLCHAIN}/clang++")
set(CMAKE_AR           "${_IOS_TOOLCHAIN}/ar")
set(CMAKE_RANLIB       "${_IOS_TOOLCHAIN}/ranlib")
set(CMAKE_STRIP        "${_IOS_TOOLCHAIN}/strip")

set(CMAKE_C_COMPILER_TARGET   "arm64-apple-ios${CMAKE_OSX_DEPLOYMENT_TARGET}")
set(CMAKE_CXX_COMPILER_TARGET "arm64-apple-ios${CMAKE_OSX_DEPLOYMENT_TARGET}")
set(CMAKE_OBJC_COMPILER_TARGET "arm64-apple-ios${CMAKE_OSX_DEPLOYMENT_TARGET}")

# Allow CMake try_compile to succeed without an Apple Developer provisioning profile.
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
set(CMAKE_XCODE_ATTRIBUTE_CODE_SIGNING_ALLOWED NO)
set(CMAKE_XCODE_ATTRIBUTE_CODE_SIGNING_REQUIRED NO)

set(CMAKE_FIND_ROOT_PATH "${_IOS_SDK}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
