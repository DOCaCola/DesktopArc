# SPDX-License-Identifier: MPL-2.0
# Build one architecture per tree. Apple libtool selects that slice from
# universal libraries. Xcode links the resulting archive through a single path.
if(NOT CMAKE_OSX_ARCHITECTURES MATCHES "^(arm64|x86_64)$")
  message(FATAL_ERROR "Choose arm64 or x86_64 for a client archive")
endif()
set(client_archives
  arc-client-session arc-apple-trust arc-media arc-direct arc-client arc-nearby arc-discovery arc-audio
  arc-keymap arc-broker-link arc-broker-ice arc-relay arc-transfers arc-files arc-clipboard
  arc-transport arc-mapping arc-xml arc-broker-protocol arc-session arc-proto arc-identity
  datachannel usrsctp srtp2 juice protobuf::libprotobuf OpenSSL::SSL OpenSSL::Crypto)
set(inputs)
foreach(archive IN LISTS client_archives)
  list(APPEND inputs "$<TARGET_FILE:${archive}>")
endforeach()
list(APPEND inputs "${OPUS_LIBRARY}")
set(product "${CMAKE_CURRENT_BINARY_DIR}/libDesktopArcCore.a")
add_custom_command(OUTPUT "${product}"
  COMMAND xcrun libtool -static -arch_only "${CMAKE_OSX_ARCHITECTURES}" -o "${product}" ${inputs}
  DEPENDS ${inputs} "${CMAKE_CURRENT_LIST_FILE}"
  COMMENT "Archive DesktopArcCore for ${CMAKE_OSX_ARCHITECTURES}" VERBATIM)
add_custom_target(arc-apple-client DEPENDS "${product}")
