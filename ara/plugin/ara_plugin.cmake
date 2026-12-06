# Auto Malign ARA (ARA phase 3). Include after JUCE and the am_engine target are available.
include(${CMAKE_CURRENT_LIST_DIR}/../ara_sdk.cmake)

juce_add_plugin(AutoMalignARA
  VERSION 0.1.5
  COMPANY_NAME "KracKill$"
  BUNDLE_ID com.whatiphmedia.automalignara
  PLUGIN_MANUFACTURER_CODE Wiph
  PLUGIN_CODE AmAr
  PRODUCT_NAME "Auto Malign ARA"
  DESCRIPTION "Auto Malign as an ARA 2 clip effect (Live 13, Studio One)"
  FORMATS VST3
  VST3_CATEGORIES Fx Tools
  IS_SYNTH FALSE
  NEEDS_MIDI_INPUT FALSE
  NEEDS_MIDI_OUTPUT FALSE
  IS_ARA_EFFECT TRUE
  COPY_PLUGIN_AFTER_BUILD FALSE)

target_sources(AutoMalignARA PRIVATE ${CMAKE_CURRENT_LIST_DIR}/AraPlugin.cpp)
target_compile_definitions(AutoMalignARA PUBLIC
  JUCE_WEB_BROWSER=0
  JUCE_USE_CURL=0
  JUCE_USE_MP3AUDIOFORMAT=1
  JUCE_VST3_CAN_REPLACE_VST2=0
  JUCE_DISPLAY_SPLASH_SCREEN=0)
if(MSVC)
  target_compile_definitions(AutoMalignARA PRIVATE _USE_MATH_DEFINES)
  target_compile_options(AutoMalignARA PRIVATE /bigobj)
endif()
target_link_libraries(AutoMalignARA
  PRIVATE
    am_engine
    juce::juce_audio_utils
  PUBLIC
    juce::juce_recommended_config_flags
    juce::juce_recommended_warning_flags)
