# Set the minimum version of CMAKE that is required
cmake_minimum_required(VERSION 3.4.1)

set(VOLTA_PGO_MODE "none" CACHE STRING "Clang PGO mode: none, generate, or use")
set(VOLTA_PGO_PROFILE "" CACHE FILEPATH "Absolute path to merged .profdata file for VOLTA_PGO_MODE=use")

if(VOLTA_PGO_MODE STREQUAL "generate")
  message(STATUS "Volta Lynx PGO: enabling instrumentation (-fprofile-generate)")
  add_definitions(-DVOLTA_PGO_GENERATE)
  set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -fprofile-generate")
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fprofile-generate")
  set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} -fprofile-generate")
elseif(VOLTA_PGO_MODE STREQUAL "use")
  if(NOT VOLTA_PGO_PROFILE OR NOT EXISTS "${VOLTA_PGO_PROFILE}")
    message(FATAL_ERROR
            "VOLTA_PGO_MODE=use requires an existing VOLTA_PGO_PROFILE file (got: '${VOLTA_PGO_PROFILE}')")
  endif()
  message(STATUS "Volta Lynx PGO: applying profile ${VOLTA_PGO_PROFILE}")
  set(VOLTA_PGO_USE_FLAGS
      "-fprofile-use=${VOLTA_PGO_PROFILE} -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date -Wno-error=profile-instr-unprofiled -Wno-error=profile-instr-out-of-date -Wno-backend-plugin -Wno-error=backend-plugin")
  set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${VOLTA_PGO_USE_FLAGS}")
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${VOLTA_PGO_USE_FLAGS}")
elseif(NOT VOLTA_PGO_MODE STREQUAL "none")
  message(FATAL_ERROR
          "Unsupported VOLTA_PGO_MODE='${VOLTA_PGO_MODE}' (expected none|generate|use)")
endif()

# According to the build variant, 
# import the CMakeLists-impl.cmake file to compile the native methods.
include(${CMAKE_CURRENT_SOURCE_DIR}/CMakeLists_impl/${FLAVOR_NAME}${BUILD_TYPE}${ANDROID_ABI}/CMakeLists.txt)
