# Auto Malign ARA Probe (ARA phase 1). Include after JUCE is available.
# Needs the ARA SDK (ARA_API + ARA_Library); fetched here unless AM_ARA_SDK_DIR is set.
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

juce_add_plugin(AMAraProbe
  VERSION 0.2.0
  COMPANY_NAME "KracKill$"
  BUNDLE_ID com.whatiphmedia.amaraprobe
  PLUGIN_MANUFACTURER_CODE Wiph
  PLUGIN_CODE AmPr
  PRODUCT_NAME "Auto Malign ARA Probe"
  DESCRIPTION "Logs what an ARA 2 host supports (Auto Malign phase 1)"
  FORMATS VST3
  VST3_CATEGORIES Fx Tools
  IS_SYNTH FALSE
  NEEDS_MIDI_INPUT FALSE
  NEEDS_MIDI_OUTPUT FALSE
  IS_ARA_EFFECT TRUE
  COPY_PLUGIN_AFTER_BUILD FALSE)

target_sources(AMAraProbe PRIVATE ${CMAKE_CURRENT_LIST_DIR}/Probe.cpp)
target_compile_definitions(AMAraProbe PUBLIC
  JUCE_WEB_BROWSER=0
  JUCE_USE_CURL=0
  JUCE_USE_MP3AUDIOFORMAT=1
  JUCE_VST3_CAN_REPLACE_VST2=0
  JUCE_DISPLAY_SPLASH_SCREEN=0)
if(MSVC)
  target_compile_options(AMAraProbe PRIVATE /bigobj)
endif()
target_link_libraries(AMAraProbe
  PRIVATE
    juce::juce_audio_utils
  PUBLIC
    juce::juce_recommended_config_flags
    juce::juce_recommended_warning_flags)
