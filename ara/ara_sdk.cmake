# The ARA SDK (ARA_API + ARA_Library), shared by the ARA targets. Fetched unless AM_ARA_SDK_DIR is set.
include_guard(GLOBAL)
if(NOT AM_ARA_SDK_DIR)
  include(FetchContent)
  FetchContent_Declare(ara_sdk
    GIT_REPOSITORY https://github.com/Celemony/ARA_SDK.git
    GIT_TAG releases/2.2.0
    GIT_SHALLOW TRUE
    GIT_SUBMODULES "ARA_API;ARA_Library")
  FetchContent_MakeAvailable(ara_sdk)
  set(AM_ARA_SDK_DIR "${ara_sdk_SOURCE_DIR}")
endif()
juce_set_ara_sdk_path("${AM_ARA_SDK_DIR}")
