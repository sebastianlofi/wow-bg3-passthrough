# clang-cl.cmake: a CMake toolchain for the Windows cross-builds (vmangos, and anything else built with CMake), the
# same compiler, runtime and SDK as release/win/cross-env.sh: clang-cl and lld-link from the pinned LLVM release on
# PATH, Microsoft's C runtime and Windows SDK as xwin lays them out in $WOWBG3_WINSDK (crt/, sdk/). 64-bit, /MD.
#   cmake -G Ninja -DCMAKE_TOOLCHAIN_FILE=release/win/clang-cl.cmake ...
set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_VERSION 10.0)
set(CMAKE_SYSTEM_PROCESSOR AMD64)

set(_sdk "$ENV{WOWBG3_WINSDK}")
if(NOT _sdk OR NOT EXISTS "${_sdk}/crt/include" OR NOT EXISTS "${_sdk}/sdk/include/um")
  message(FATAL_ERROR "WOWBG3_WINSDK is not the xwin folder with crt/ and sdk/ (got '${_sdk}')")
endif()

set(CMAKE_C_COMPILER clang-cl)
set(CMAKE_CXX_COMPILER clang-cl)
set(CMAKE_LINKER lld-link)
set(CMAKE_AR llvm-lib)
set(CMAKE_RC_COMPILER llvm-rc)
set(CMAKE_MT llvm-mt)
set(CMAKE_C_COMPILER_TARGET x86_64-pc-windows-msvc)
set(CMAKE_CXX_COMPILER_TARGET x86_64-pc-windows-msvc)
set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreadedDLL)

set(_inc "-imsvc \"${_sdk}/crt/include\" -imsvc \"${_sdk}/sdk/include/ucrt\" -imsvc \"${_sdk}/sdk/include/um\" -imsvc \"${_sdk}/sdk/include/shared\"")
set(CMAKE_C_FLAGS_INIT "--target=x86_64-pc-windows-msvc /Brepro ${_inc}")
# MSVC takes a narrowing conversion in a case label (vmangos has `case -2:` on a uint32 switch); clang-cl makes it an
# error unless told to take it as MSVC does.
set(CMAKE_CXX_FLAGS_INIT "--target=x86_64-pc-windows-msvc /Brepro /EHsc -Wno-c++11-narrowing ${_inc}")
set(CMAKE_RC_FLAGS_INIT "-I \"${_sdk}/sdk/include/um\" -I \"${_sdk}/sdk/include/shared\"")
set(_lib "/libpath:\"${_sdk}/crt/lib/x86_64\" /libpath:\"${_sdk}/sdk/lib/um/x86_64\" /libpath:\"${_sdk}/sdk/lib/ucrt/x86_64\"")
set(CMAKE_EXE_LINKER_FLAGS_INIT "/Brepro ${_lib}")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "/Brepro ${_lib}")
set(CMAKE_MODULE_LINKER_FLAGS_INIT "/Brepro ${_lib}")

set(CMAKE_FIND_ROOT_PATH "${_sdk}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
