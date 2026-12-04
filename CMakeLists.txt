cmake_minimum_required(VERSION 3.21)
project(WiiUDRCDongle LANGUAGES C CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Static CRT: single self-contained exe, no VC++ redistributable needed.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

if(MSVC)
  add_compile_options("$<$<COMPILE_LANGUAGE:CXX>:/W4;/utf-8;/permissive-;/Zc:__cplusplus>")
  add_compile_definitions(_CRT_SECURE_NO_WARNINGS UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)
endif()

add_subdirectory(third_party/drc-x264)

# Dongle backend: USB plumbing (enumeration, driver install, WinUSB, mode switch)
# and the AIC8800 chip driver.
add_library(dongle STATIC
  src/usb/devenum.cpp
  src/usb/driver_install.cpp
  src/usb/driver_setup.cpp
  src/usb/winusb_device.cpp
  src/usb/modeswitch.cpp
  src/aic/aic_usb.cpp
  src/aic/wifi.cpp
  src/core/event_loop.cpp
  src/net/ieee80211.cpp
  src/net/crypto.cpp
  src/net/wpa.cpp
  src/net/wps.cpp
  src/net/ap.cpp
  src/net/ip.cpp
  src/drc/input.cpp
  src/drc/stick_cal.cpp
  src/drc/session.cpp
  src/drc/session_cmd.cpp
  src/drc/session_audio.cpp
  src/drc/session_video.cpp
  src/drc/session_diag.cpp
  src/drc/pad_clock.cpp
  src/video/h264_encoder.cpp
  src/video/streamer.cpp
  src/video/convert.cpp
  src/core/dongle.cpp
)
target_include_directories(dongle PUBLIC src)
target_link_libraries(dongle PUBLIC x264 setupapi cfgmgr32 newdev winusb shell32 ole32 bcrypt)

# UI toolkit (Direct2D/DirectWrite) and the GamePad's own interface.
add_library(ui STATIC
  src/ui/gfx.cpp
  src/ui/float_icons.cpp
  src/ui/wiiu_texture.cpp
  src/ui/float_bg.cpp
  src/ui/assets.cpp
  src/ui/wiisound.cpp
  src/pad/shell.cpp
  src/pad/shell_keyboard.cpp
  src/pad/shell_keyboard_draw.cpp
  src/pad/keyboard_layout.cpp
  src/pad/shell_status.cpp
  src/pad/shell_items.cpp
  src/pad/shell_graph.cpp
  src/pad/shell_sticks.cpp
  src/pad/shell_windows.cpp
  src/pad/shell_input.cpp
  src/pad/shell_activate.cpp
  src/pad/shell_popups.cpp
  src/pad/shell_anim.cpp
  src/pad/shell_menu.cpp
  src/pad/shell_settings.cpp
  src/pad/shell_aod.cpp
  src/pad/shell_space.cpp
  src/pad/shell_space_draw.cpp
  src/pad/shell_space_launch.cpp
  src/win/usbip_server.cpp
  src/win/usbip_client.cpp
  src/win/switch_pro.cpp
  src/win/x360_pad.cpp
)
target_include_directories(ui PUBLIC src)
target_link_libraries(ui PUBLIC dongle d2d1 dwrite windowscodecs ws2_32 urlmon)

# Wii U system files (font, menu sounds, floating icons, HOME Menu sounds),
# taken from the user's own Cemu dump. Kept in assets/wiiu (git-ignored: never
# committed) and embedded in the exe, which writes them out to
# %APPDATA%\WiiUDRCDongle\wiiu on first use. Missing ones are copied from what
# the app imported there before; a build without them falls back to Cemu at run time.
set(WIIU_ASSETS CafeStd.ttf cafe_barista_men.bfsar Men2.pack
    SE_HBM_APPER.dsp SE_HBM_DISAPPEAR.dsp SE_HBM_DISAPPEAR_OFF.dsp LoadingIcon.szs
    SE_SKB_APPEAR_KEYBOARD.dsp SE_SKB_BTN_MODE_CLOSE.dsp SE_SKB_KEY_GLYPH_DOWN.dsp SE_SKB_KEY_DELETE_UP.dsp
    SE_SKB_KEY_ENTER_UP.dsp SE_SKB_KEY_CAPS_ON_UP.dsp SE_SKB_KEY_CAPS_OFF_UP.dsp SE_SKB_SELECT_CURSOR.dsp
    SE_SKB_KEY_CHANGE_UP.dsp)
set(WIIU_ASSET_DIR ${CMAKE_SOURCE_DIR}/assets/wiiu)
set(WIIU_RC "")
set(WIIU_ID 1000)  # resource id 1000 + index in WIIU_ASSETS (same order in src/ui/assets.cpp)
foreach(f ${WIIU_ASSETS})
  if(NOT EXISTS ${WIIU_ASSET_DIR}/${f} AND EXISTS "$ENV{APPDATA}/WiiUDRCDongle/wiiu/${f}")
    file(COPY "$ENV{APPDATA}/WiiUDRCDongle/wiiu/${f}" DESTINATION ${WIIU_ASSET_DIR})
  endif()
  if(EXISTS ${WIIU_ASSET_DIR}/${f})
    string(APPEND WIIU_RC "${WIIU_ID} RCDATA \"${WIIU_ASSET_DIR}/${f}\"\n")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${WIIU_ASSET_DIR}/${f})
  endif()
  math(EXPR WIIU_ID "${WIIU_ID} + 1")
endforeach()
file(WRITE ${CMAKE_BINARY_DIR}/wiiu_assets.rc "${WIIU_RC}")

# The tray application.

add_executable(WiiUDRCDongle WIN32
  ${CMAKE_BINARY_DIR}/wiiu_assets.rc
  src/app/main.cpp
  src/app/controller.cpp
  src/app/controller_audio.cpp
  src/app/controller_messages.cpp
  src/app/controller_dongle.cpp
  src/app/controller_pad.cpp
  src/app/controller_input.cpp
  src/app/controller_ui.cpp
  src/app/controller_space.cpp
  src/battery/tracker.cpp
  src/battery/charge.cpp
  src/battery/store.cpp
  src/battery/drain_model.cpp
  src/battery/sessions.cpp
  src/battery/ocv.cpp
  src/battery/state_map.cpp
  src/battery/learn.cpp
  src/battery/volt_track.cpp
  src/app/settings.cpp
  src/app/tray.cpp
  src/app/settings_window.cpp
  src/app/settings_window_layout.cpp
  src/app/settings_window_space.cpp
  src/app/monitor_windows.cpp
  src/app/emulator_window.cpp
  src/win/screen_capture.cpp
  src/win/touch_inject.cpp
  src/win/audio_loopback.cpp
  src/win/virtual_mic.cpp
  src/win/virtual_camera.cpp
  src/win/virtual_display.cpp
  src/win/camera_host.cpp
  src/win/camera_decoder.cpp
  src/space/space_host.cpp
  src/space/space_host_launch.cpp
  src/space/space_host_watch.cpp
  src/space/space_host_state.cpp
  src/space/space_host_input.cpp
  src/space/app_audio.cpp
  src/space/app_volume.cpp
  src/win/pcm_fifo.cpp
  src/space/catalog.cpp
  src/space/window_capture.cpp
  src/space/window_picture.cpp
)
target_link_libraries(WiiUDRCDongle PRIVATE ui netapi32 secur32 wtsapi32 mfplat mf mfuuid mfsensorgroup wmcodecdspuuid
                      windowsapp dwmapi d3d11 dxgi userenv)
add_custom_command(TARGET WiiUDRCDongle POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_directory
          ${CMAKE_SOURCE_DIR}/firmware $<TARGET_FILE_DIR:WiiUDRCDongle>/firmware)

# Command-line tool for bring-up and driver management.
add_executable(drcctl tools/drcctl.cpp src/win/screen_capture.cpp)
target_link_libraries(drcctl PRIVATE dongle)
# Firmware is loaded from <exe dir>/firmware at runtime.
add_custom_command(TARGET drcctl POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_directory
          ${CMAKE_SOURCE_DIR}/firmware $<TARGET_FILE_DIR:drcctl>/firmware)

add_executable(selftest tests/selftest.cpp)
target_link_libraries(selftest PRIVATE dongle)

# Offline simulation of the battery estimator (no hardware).
add_executable(battery_test tests/battery_test.cpp src/battery/tracker.cpp src/battery/charge.cpp src/battery/store.cpp src/battery/drain_model.cpp src/battery/sessions.cpp src/battery/ocv.cpp
               src/battery/state_map.cpp src/battery/learn.cpp src/battery/volt_track.cpp)
target_include_directories(battery_test PRIVATE src)

# Virtual camera ("Wii U GamePad" webcam): COM media source DLL for
# MFCreateVirtualCamera, plus a test tool. The DLL is built next to the exe.
add_library(WiiUDRCCamera SHARED src/vcam/vcam_dll.cpp src/vcam/WiiUDRCCamera.def)
target_include_directories(WiiUDRCCamera PRIVATE src)
target_link_libraries(WiiUDRCCamera PRIVATE mfplat mf mfuuid ole32 advapi32 winmm)
add_executable(vcamtest tools/vcamtest.cpp src/win/virtual_camera.cpp)
target_include_directories(vcamtest PRIVATE src)
target_link_libraries(vcamtest PRIVATE mfplat mf mfuuid mfsensorgroup mfreadwrite ole32 shell32 advapi32)
add_dependencies(vcamtest WiiUDRCCamera)
add_dependencies(WiiUDRCDongle WiiUDRCCamera)  # (built next to the exe)

# "Second espace": the module injected into programs launched on the GamePad
# (hides their windows, fakes focus and placement, feeds their input), built
# on MinHook (BSD-2), plus a feasibility probe.
add_library(minhook STATIC
  third_party/minhook/src/buffer.c
  third_party/minhook/src/hook.c
  third_party/minhook/src/trampoline.c
  third_party/minhook/src/hde/hde64.c
  third_party/minhook/src/hde/hde32.c
)
target_include_directories(minhook PUBLIC third_party/minhook/include)
add_library(space_hook SHARED src/space/space_hook.cpp)
target_include_directories(space_hook PRIVATE src)
target_link_libraries(space_hook PRIVATE minhook dwmapi comctl32 user32)
# Offline renders of the Wii U menu sounds (nothing played), next to the app.
add_executable(sndtest tools/sndtest.cpp)
target_include_directories(sndtest PRIVATE src)
target_link_libraries(sndtest PRIVATE ui)
add_executable(apltest tools/apltest.cpp)
add_executable(appaudiotest tools/appaudiotest.cpp src/space/app_audio.cpp src/space/app_volume.cpp src/win/pcm_fifo.cpp)
target_include_directories(appaudiotest PRIVATE src)
target_compile_features(appaudiotest PRIVATE cxx_std_20)

add_executable(space_proto tools/space_proto.cpp)
target_include_directories(space_proto PRIVATE src)
target_link_libraries(space_proto PRIVATE d3d11 dxgi dwmapi windowsapp shell32)
add_dependencies(space_proto space_hook)
add_executable(touchtest WIN32 tools/touchtest.cpp)  # (touch test window, with space_proto)
target_link_libraries(touchtest PRIVATE user32 shell32)
add_executable(vddtest tools/vddtest.cpp src/win/virtual_display.cpp)  # (Second écran's virtual display)
target_include_directories(vddtest PRIVATE src)
target_link_libraries(vddtest PRIVATE setupapi newdev urlmon bcrypt)
add_executable(resizetest WIN32 tools/resizetest.cpp)  # (window resizing itself, with space_proto)
target_link_libraries(resizetest PRIVATE user32 gdi32 shell32)
add_dependencies(WiiUDRCDongle space_hook)  # (built next to the exe)

# Stick calibration checks (no hardware).
add_executable(stick_test tests/stick_test.cpp src/drc/stick_cal.cpp)
target_include_directories(stick_test PRIVATE src)
