# SPDX-License-Identifier: MPL-2.0
# Compile the actual application decoder and presenter against the native client.
enable_language(Swift)
set(app_dir "${CMAKE_CURRENT_SOURCE_DIR}/../apps/macos-client/DesktopArc")
set(video_dir "${app_dir}/Video")
set(shader "${CMAKE_CURRENT_BINARY_DIR}/VideoScaling.air")
set(library "${CMAKE_CURRENT_BINARY_DIR}/default.metallib")
add_custom_command(OUTPUT "${library}"
  COMMAND xcrun -sdk macosx metal -c "${video_dir}/VideoScaling.metal" -o "${shader}"
  COMMAND xcrun -sdk macosx metallib "${shader}" -o "${library}"
  DEPENDS "${video_dir}/VideoScaling.metal" BYPRODUCTS "${shader}" VERBATIM)
add_custom_target(video-shaders DEPENDS "${library}")
add_library(video-bridge STATIC tests/swift_video.cpp)
target_link_libraries(video-bridge PRIVATE session-fixture arc-client-session)
add_executable(arc-video-check MACOSX_BUNDLE tests/video.swift tests/AccountFixture.swift tests/NearbyFixture.swift
  client/Keyboard.swift tests/KeyboardFixture.swift
  client/Sharing.swift tests/SharingFixture.swift "${app_dir}/Session/ClipboardSharing.swift"
  "${app_dir}/Session/FileTransfers.swift"
  "${app_dir}/Computers/ClipboardSettings.swift" "${app_dir}/Computers/FileTransferSettings.swift"
  client/Gamepad.swift "${app_dir}/Session/GameControllers.swift"
  "${app_dir}/Computers/KeyboardSettings.swift" "${app_dir}/Session/MacKeyboard.swift"
  client/NearbyBrowser.swift "${app_dir}/Computers/NearbyList.swift"
  "${app_dir}/Computers/StreamSettings.swift" "${app_dir}/Computers/SoundSettings.swift"
  "${video_dir}/DecoderFormats.swift" client/StreamOptions.swift
  client/SessionStatus.swift tests/StatusFixture.swift "${app_dir}/Session/CursorShape.swift" "${app_dir}/Session/SharedPointersView.swift"
  client/SignIn.swift client/StreamEvents.swift client/StreamSession.swift client/BrokerEnrollment.swift client/BrokerAccount.swift
  "${app_dir}/SettingsForm.swift" "${app_dir}/Computers/Account.swift"
  "${app_dir}/Computers/AccountSettings.swift" "${app_dir}/Computers/SystemProxy.swift"
  "${video_dir}/VideoDecoder.swift" "${video_dir}/VideoPresenter.swift"
  "${video_dir}/AnnexB.swift" "${video_dir}/AV1.swift")
target_link_libraries(arc-video-check PRIVATE video-bridge "-framework SystemConfiguration" "-framework Carbon"
  "-framework GameController" "-framework CoreHaptics")
target_include_directories(arc-video-check PRIVATE client)
add_dependencies(arc-video-check video-shaders)
set_property(TARGET arc-video-check APPEND PROPERTY LINK_DEPENDS "${library}")
add_custom_command(TARGET arc-video-check POST_BUILD
  COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_BUNDLE_CONTENT_DIR:arc-video-check>/Resources"
  COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${library}"
          "$<TARGET_BUNDLE_CONTENT_DIR:arc-video-check>/Resources/default.metallib" VERBATIM)
set(bridge "${CMAKE_CURRENT_SOURCE_DIR}/tests/swift_video.h")
set_target_properties(arc-video-check PROPERTIES
  Swift_LANGUAGE_VERSION 6
  XCODE_ATTRIBUTE_SWIFT_OBJC_BRIDGING_HEADER "${bridge}"
  XCODE_ATTRIBUTE_SWIFT_VERSION 6.0
  XCODE_ATTRIBUTE_CODE_SIGN_IDENTITY "-")
target_compile_options(arc-video-check PRIVATE -parse-as-library)
if(NOT CMAKE_GENERATOR STREQUAL "Xcode")
  target_compile_options(arc-video-check PRIVATE -import-objc-header "${bridge}")
endif()
add_test(NAME swift_status COMMAND arc-video-check status)
set_tests_properties(swift_status PROPERTIES TIMEOUT 20)
add_test(NAME swift_sharing COMMAND arc-video-check sharing)
set_tests_properties(swift_sharing PROPERTIES TIMEOUT 20)
add_test(NAME swift_keyboard COMMAND arc-video-check keyboard)
set_tests_properties(swift_keyboard PROPERTIES TIMEOUT 20)
add_test(NAME swift_nearby COMMAND arc-video-check nearby)
set_tests_properties(swift_nearby PROPERTIES TIMEOUT 20)
add_test(NAME swift_proxy COMMAND arc-video-check system-proxy)
set_tests_properties(swift_proxy PROPERTIES TIMEOUT 20)
add_test(NAME swift_video COMMAND arc-video-check "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
set_tests_properties(swift_video PROPERTIES TIMEOUT 50 SKIP_RETURN_CODE 77)
add_test(NAME swift_direct COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/tests/probe.py"
         $<TARGET_FILE:probe-host-test> $<TARGET_FILE:arc-video-check> --swift)
set_tests_properties(swift_direct PROPERTIES TIMEOUT 70 SKIP_RETURN_CODE 77 RESOURCE_LOCK host_udp)
add_test(NAME swift_broker COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/tests/account_probe.py"
         $<TARGET_FILE:arc-broker> $<TARGET_FILE:probe-host-test> $<TARGET_FILE:arc-probe>
         "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures" --swift $<TARGET_FILE:arc-video-check>)
set_tests_properties(swift_broker PROPERTIES TIMEOUT 90 SKIP_RETURN_CODE 77 RESOURCE_LOCK host_udp)
