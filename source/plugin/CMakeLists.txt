# MAC-4: macOS also builds the Audio Unit (Logic and GarageBand load only AUs)
if(APPLE)
    set(MS2K_PLUGIN_FORMATS VST3 AU)
elseif(WIN32)
    set(MS2K_PLUGIN_FORMATS VST3)
else()   # Linux: JUCE's Standalone wrapper is the panel app there (audio and MIDI through JUCE; no ImGui GUI on Linux)
    set(MS2K_PLUGIN_FORMATS VST3 Standalone)
endif()
# MS2000R VST3 (phase 1; phase 2 = VST3-2: the vector panel editor, state in the project). Built only with -DMS2K_BUILD_VST3=ON, in its own build folder (build_vst).
# MULTI-MODEL: the same source as two plugins - each one model (ms2kSetModel), its own plugin ID, settings and ROM
# folder (~/.config/<name>/home.txt, %APPDATA%\<name>\home.txt) - so a host can run an MS2000R and a microKORG side by side.
function(ms2k_add_plugin target name code bundle microkorg)
    juce_add_plugin(${target}
        COMPANY_NAME "MS2000 emulation project"
        PRODUCT_NAME "${name}"
        PLUGIN_MANUFACTURER_CODE Msem
        PLUGIN_CODE ${code}
        FORMATS ${MS2K_PLUGIN_FORMATS}
        BUNDLE_ID ${bundle}
        IS_SYNTH TRUE
        NEEDS_MIDI_INPUT TRUE
        NEEDS_MIDI_OUTPUT TRUE
        IS_MIDI_EFFECT FALSE
        EDITOR_WANTS_KEYBOARD_FOCUS FALSE
        COPY_PLUGIN_AFTER_BUILD FALSE
        VST3_CATEGORIES Instrument Synth)
    juce_generate_juce_header(${target})
    target_sources(${target} PRIVATE PluginProcessor.cpp PluginEditor.cpp)
    target_include_directories(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/source)
    target_compile_definitions(${target} PUBLIC
        JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_VST3_CAN_REPLACE_VST2=0 JUCE_DISPLAY_SPLASH_SCREEN=0
        MS2K_PLUGIN_NAME="${name}" MS2K_PLUGIN_MICROKORG=${microkorg})
    target_link_libraries(${target} PRIVATE ms2000
        juce::juce_audio_utils juce::juce_audio_processors
        PUBLIC juce::juce_recommended_config_flags juce::juce_recommended_warning_flags)
endfunction()
ms2k_add_plugin(MS2000R_VST MS2000R Ms2r io.github.ms2000r-emu.plugin 0)
ms2k_add_plugin(MicroKORG_VST microKORG Mkrg io.github.ms2000r-emu.microkorg 1)
ms2k_pgo(MS2000R_VST_VST3)   # PGO-1: opt-in (MS2K_PGO=GEN/USE), the linked plugin module

# A console host that loads the built .vst3 like a DAW does and renders a note through processBlock.
juce_add_console_app(MS2000R_HostTest PRODUCT_NAME "MS2000R_HostTest")
juce_generate_juce_header(MS2000R_HostTest)
target_sources(MS2000R_HostTest PRIVATE HostTest.cpp)
target_compile_definitions(MS2000R_HostTest PRIVATE JUCE_PLUGINHOST_VST3=1 JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_MODAL_LOOPS_PERMITTED=1)
target_link_libraries(MS2000R_HostTest PRIVATE juce::juce_audio_processors juce::juce_audio_formats juce::juce_audio_utils
    PUBLIC juce::juce_recommended_config_flags)

# FLASHDUMP-1 (2026-10-08): MS2000 Flash Tool - installs unknown-technologies' flash-dump update and reads the 1 MB
# flash of a real MS2000 / MS2000R over MIDI (source/tools/flashdump, protocol in ms2k_ipl, tested by ipl_e2e).
juce_add_gui_app(MS2000FlashTool PRODUCT_NAME "MS2000 Flash Tool" COMPANY_NAME "MS2000 emulation project")
juce_generate_juce_header(MS2000FlashTool)
target_sources(MS2000FlashTool PRIVATE ${CMAKE_SOURCE_DIR}/source/tools/flashdump/FlashToolApp.cpp)
target_include_directories(MS2000FlashTool PRIVATE ${CMAKE_SOURCE_DIR}/source)
target_compile_definitions(MS2000FlashTool PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_MODAL_LOOPS_PERMITTED=1 JUCE_DISPLAY_SPLASH_SCREEN=0)
target_link_libraries(MS2000FlashTool PRIVATE ms2k_ipl juce::juce_gui_basics juce::juce_audio_devices
    PUBLIC juce::juce_recommended_config_flags)
# ... and the emulated MS2000R on two MIDI ports, to try the tool without a real unit (loopMIDI)
juce_add_console_app(MS2000IplBridge PRODUCT_NAME "MS2000IplBridge")
juce_generate_juce_header(MS2000IplBridge)
target_sources(MS2000IplBridge PRIVATE ${CMAKE_SOURCE_DIR}/source/tools/flashdump/IplBridge.cpp)
target_include_directories(MS2000IplBridge PRIVATE ${CMAKE_SOURCE_DIR}/source)
target_compile_definitions(MS2000IplBridge PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0)
target_link_libraries(MS2000IplBridge PRIVATE ms2000 juce::juce_audio_devices PUBLIC juce::juce_recommended_config_flags)

# MULTI-1 (2026-10-02): several instances per process. The host loads this small VST3 module; the JUCE plugin above
# travels in the bundle as Contents/Resources/<name>_engine.dll (macOS: <name>_engine) and every instance after the first
# runs from its own copy of it (see shim/ms2k_vst3_shim.cpp). Result: build_vst/VST3_multi/<file>.vst3
# MULTI-MODEL: for both plugins; each loader is built with its plugin's name (engine file, temp folder, the variable
# naming its binary) and, for the AU, the factory JUCE names after it (PRODUCT_NAME as a C identifier + AUFactory).
# The optional third argument is the bundle's file name, when it must differ from <name>: KORG's own microKORG plugin is
# also microKORG.vst3 / microKORG.component, and hosts that key plugins by file name (REAPER) see only one of the two -
# or a copy into the same folder replaces KORG's. Only the bundle and the loader file take it; <name> stays the plugin's
# name, its engine file, temp folder and settings folder.
function(ms2k_add_multi target name)
    set(file ${name})
    if(ARGC GREATER 2)
        set(file ${ARGV2})
    endif()
    string(MAKE_C_IDENTIFIER ${name} ident)
    set(sdk ${JUCE_MODULES_DIR}/juce_audio_processors/format_types/VST3_SDK)   # the VST3 SDK headers JUCE carries
    if(WIN32)
        add_library(${target}_Shim SHARED shim/ms2k_vst3_shim.cpp
            ${sdk}/pluginterfaces/base/coreiids.cpp ${sdk}/pluginterfaces/base/funknown.cpp)
        target_include_directories(${target}_Shim PRIVATE ${sdk})
        target_compile_definitions(${target}_Shim PRIVATE MS2K_SHIM_NAME="${name}")
        target_link_libraries(${target}_Shim PRIVATE ole32)
        set_target_properties(${target}_Shim PROPERTIES OUTPUT_NAME ${file} SUFFIX .vst3)
        add_dependencies(${target}_Shim ${target}_VST3)
        set(multi ${CMAKE_BINARY_DIR}/VST3_multi/${file}.vst3)
        add_custom_command(TARGET ${target}_Shim POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E rm -rf ${multi}
            COMMAND ${CMAKE_COMMAND} -E make_directory ${multi}/Contents/x86_64-win ${multi}/Contents/Resources
            COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:${target}_VST3> ${multi}/Contents/Resources/${name}_engine.dll
            COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:${target}_Shim> ${multi}/Contents/x86_64-win/${file}.vst3)
    elseif(APPLE)
        # MAC-4: the same on macOS - JUCE's bundle with its binary moved to Contents/Resources/<name>_engine and the
        # loader module as Contents/MacOS/<name>. Ad-hoc signed (the engine first: it is code outside Contents/MacOS).
        add_library(${target}_Shim MODULE shim/ms2k_vst3_shim.cpp
            ${sdk}/pluginterfaces/base/coreiids.cpp ${sdk}/pluginterfaces/base/funknown.cpp)
        target_include_directories(${target}_Shim PRIVATE ${sdk})
        target_compile_definitions(${target}_Shim PRIVATE MS2K_SHIM_NAME="${name}")
        target_compile_features(${target}_Shim PRIVATE cxx_std_17)
        set_target_properties(${target}_Shim PROPERTIES CXX_VISIBILITY_PRESET hidden PREFIX "" SUFFIX "" OUTPUT_NAME ${name}_shim)
        target_link_libraries(${target}_Shim PRIVATE "-framework CoreFoundation")
        add_dependencies(${target}_Shim ${target}_VST3)
        set(multi ${CMAKE_BINARY_DIR}/VST3_multi/${file}.vst3)   # the bundle takes <file>; its Info.plist still names the executable <name>
        add_custom_command(TARGET ${target}_Shim POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E rm -rf ${multi}
            COMMAND ${CMAKE_COMMAND} -E copy_directory $<TARGET_BUNDLE_DIR:${target}_VST3> ${multi}
            COMMAND ${CMAKE_COMMAND} -E rename ${multi}/Contents/MacOS/${name} ${multi}/Contents/Resources/${name}_engine
            COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:${target}_Shim> ${multi}/Contents/MacOS/${name}
            COMMAND xattr -cr ${multi}
            COMMAND codesign --force --sign - ${multi}/Contents/Resources/${name}_engine
            COMMAND codesign --force --sign - ${multi})

        # ... and the Audio Unit the same way (shim/ms2k_au_shim.cpp). Result: build_vst/AU_multi/<file>.component
        add_library(${target}_AUShim MODULE shim/ms2k_au_shim.cpp)
        target_compile_definitions(${target}_AUShim PRIVATE MS2K_SHIM_NAME="${name}" MS2K_SHIM_AU_FACTORY=${ident}AUFactory)
        target_compile_features(${target}_AUShim PRIVATE cxx_std_17)
        set_target_properties(${target}_AUShim PROPERTIES CXX_VISIBILITY_PRESET hidden PREFIX "" SUFFIX "" OUTPUT_NAME ${name}_au_shim)
        target_link_libraries(${target}_AUShim PRIVATE "-framework AudioToolbox" "-framework CoreFoundation")
        add_dependencies(${target}_AUShim ${target}_AU)
        set(aumulti ${CMAKE_BINARY_DIR}/AU_multi/${file}.component)
        add_custom_command(TARGET ${target}_AUShim POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E rm -rf ${aumulti}
            COMMAND ${CMAKE_COMMAND} -E copy_directory $<TARGET_BUNDLE_DIR:${target}_AU> ${aumulti}
            COMMAND ${CMAKE_COMMAND} -E make_directory ${aumulti}/Contents/Resources
            COMMAND ${CMAKE_COMMAND} -E rename ${aumulti}/Contents/MacOS/${name} ${aumulti}/Contents/Resources/${name}_engine
            COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:${target}_AUShim> ${aumulti}/Contents/MacOS/${name}
            COMMAND xattr -cr ${aumulti}
            COMMAND codesign --force --sign - ${aumulti}/Contents/Resources/${name}_engine
            COMMAND codesign --force --sign - ${aumulti})
    endif()
endfunction()
ms2k_add_multi(MS2000R_VST MS2000R)
ms2k_add_multi(MicroKORG_VST microKORG microKORG-emu)   # microKORG-emu.vst3 / .component: KORG's plugin is microKORG.vst3
