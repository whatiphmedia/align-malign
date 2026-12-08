# Auto Malign Probe4 (milestone 4.0: PDC / jitter / bypass latency / IPC probes). Include after JUCE is available.
juce_add_plugin(AMProbe4
  VERSION 0.1.0
  COMPANY_NAME "KracKill$"
  BUNDLE_ID com.whatiphmedia.amprobe4
  PLUGIN_MANUFACTURER_CODE Wiph
  PLUGIN_CODE AmP4
  PRODUCT_NAME "Auto Malign Probe4"
  DESCRIPTION "Phase 4 probes: song position under PDC, cross-track timing, bypass latency, IPC"
  FORMATS VST3
  VST3_CATEGORIES Fx Tools
  IS_SYNTH FALSE
  NEEDS_MIDI_INPUT FALSE
  NEEDS_MIDI_OUTPUT FALSE
  COPY_PLUGIN_AFTER_BUILD FALSE)

juce_generate_juce_header(AMProbe4)
target_sources(AMProbe4 PRIVATE ${CMAKE_CURRENT_LIST_DIR}/Probe4.cpp)
target_compile_definitions(AMProbe4 PUBLIC
  JUCE_WEB_BROWSER=0
  JUCE_USE_CURL=0
  JUCE_VST3_CAN_REPLACE_VST2=0
  JUCE_DISPLAY_SPLASH_SCREEN=0)
target_link_libraries(AMProbe4
  PRIVATE
    juce::juce_audio_utils
    juce::juce_dsp
  PUBLIC
    juce::juce_recommended_config_flags
    juce::juce_recommended_warning_flags)
