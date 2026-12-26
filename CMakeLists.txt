cmake_minimum_required(VERSION 3.13)

option(BLUEBRIDGE_LITE "Build MiSTer-only firmware for the original Pico W" OFF)
if(NOT DEFINED PICO_BOARD)
  if(BLUEBRIDGE_LITE)
    set(PICO_BOARD pico_w)
  else()
    set(PICO_BOARD pico2_w)
  endif()
endif()
if(BLUEBRIDGE_LITE)
  if(NOT PICO_BOARD STREQUAL "pico_w")
    message(FATAL_ERROR "BlueBridge Lite requires PICO_BOARD=pico_w")
  endif()
elseif(NOT PICO_BOARD STREQUAL "pico2_w")
  message(FATAL_ERROR "Full BlueBridge requires PICO_BOARD=pico2_w; use -DBLUEBRIDGE_LITE=ON for Pico W")
endif()

if(DEFINED ENV{BTSTACK_ROOT})
  set(PICO_BTSTACK_PATH $ENV{BTSTACK_ROOT} CACHE PATH "" FORCE)
elseif(EXISTS "${CMAKE_CURRENT_LIST_DIR}/deps/btstack/src/btstack.h")
  set(PICO_BTSTACK_PATH "${CMAKE_CURRENT_LIST_DIR}/deps/btstack" CACHE PATH "" FORCE)
endif()

include(pico_sdk_import.cmake)
project(mc_bluebridge C CXX ASM)

if(NOT BLUEBRIDGE_LITE)
  if(DEFINED ENV{LIBXSM3_ROOT})
    set(LIBXSM3_SOURCE_DIR $ENV{LIBXSM3_ROOT})
  elseif(EXISTS "${CMAKE_CURRENT_LIST_DIR}/deps/libxsm3/xsm3.h")
    set(LIBXSM3_SOURCE_DIR "${CMAKE_CURRENT_LIST_DIR}/deps/libxsm3")
  else()
    include(FetchContent)
    FetchContent_Declare(
      libxsm3
      GIT_REPOSITORY https://github.com/InvoxiPlayGames/libxsm3.git
      GIT_TAG master
      GIT_SHALLOW TRUE
    )
    FetchContent_GetProperties(libxsm3)
    if(NOT libxsm3_POPULATED)
      FetchContent_Populate(libxsm3)
    endif()
    set(LIBXSM3_SOURCE_DIR ${libxsm3_SOURCE_DIR})
  endif()
endif()
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)

pico_sdk_init()

# Read the shared base version and optional Lite beta suffix for UF2 metadata.
set(BB_VERSION_HEADER "${CMAKE_CURRENT_LIST_DIR}/src/bluebridge_features.h")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${BB_VERSION_HEADER}")
file(STRINGS "${BB_VERSION_HEADER}" BB_VERSION_LINE
  REGEX "^#define BLUEBRIDGE_VERSION_BASE \"[^\"]+\"$")
string(REGEX REPLACE "^#define BLUEBRIDGE_VERSION_BASE \"([^\"]+)\"$" "\\1"
  BLUEBRIDGE_FIRMWARE_VERSION "${BB_VERSION_LINE}")
if(NOT BLUEBRIDGE_FIRMWARE_VERSION MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$")
  message(FATAL_ERROR "Invalid shared BLUEBRIDGE_VERSION_BASE in ${BB_VERSION_HEADER}")
endif()
if(BLUEBRIDGE_LITE)
  file(STRINGS "${BB_VERSION_HEADER}" BB_BETA_LINE
    REGEX "^#define BLUEBRIDGE_LITE_BETA_SUFFIX \"[^\"]*\"$")
  if(NOT BB_BETA_LINE)
    message(FATAL_ERROR "Missing BLUEBRIDGE_LITE_BETA_SUFFIX in ${BB_VERSION_HEADER}")
  endif()
  string(REGEX REPLACE "^#define BLUEBRIDGE_LITE_BETA_SUFFIX \"([^\"]*)\"$" "\\1"
    BB_BETA_SUFFIX "${BB_BETA_LINE}")
  string(APPEND BLUEBRIDGE_FIRMWARE_VERSION "${BB_BETA_SUFFIX}")
endif()

add_executable(mc_bluebridge
  src/main.c
  src/bluebridge_state.c
  src/bluebridge_platform.c
  src/bt_host.c
  src/controller_input.c
  src/controller_driver.c
  src/brawler64.c
  src/hid_feedback.c
  src/usb_device.c
  src/usb_descriptors.c
  src/cdc_protocol.c
  src/config_store.c
  src/led_status.c
  src/bootsel_button.c
  src/ble_mgmt.c
)

if(BLUEBRIDGE_LITE)
  target_compile_definitions(mc_bluebridge PRIVATE BB_LITE=1 PICO_STACK_SIZE=0x1000 PICO_CORE1_STACK_SIZE=0)
  set_target_properties(mc_bluebridge PROPERTIES OUTPUT_NAME mc_bluebridge_lite)
  pico_set_program_name(mc_bluebridge "MC BlueBridge Lite")
else()
  target_sources(mc_bluebridge PRIVATE
  src/xinput_device.c
  src/dualsense_device.c
  src/ds3_device.c
  src/xbox360_auth.c
  ${LIBXSM3_SOURCE_DIR}/xsm3.c
  ${LIBXSM3_SOURCE_DIR}/usbdsec.c
  ${LIBXSM3_SOURCE_DIR}/excrypt_des.c
  ${LIBXSM3_SOURCE_DIR}/excrypt_parve.c
  src/xsm3_excrypt_sha.c
  )
endif()

target_include_directories(mc_bluebridge PRIVATE
  src
  ${LIBXSM3_SOURCE_DIR}
)

target_compile_definitions(mc_bluebridge PRIVATE XSM3_NO_DEBUGGING=1)

target_link_libraries(mc_bluebridge PUBLIC
  pico_stdlib
  pico_multicore
  pico_flash
  pico_unique_id
  hardware_flash
  hardware_watchdog
  hardware_sync
  tinyusb_device
  tinyusb_board
  pico_cyw43_arch_none
  pico_btstack_classic
  pico_btstack_ble
  pico_btstack_cyw43
  pico_btstack_flash_bank
)

# Reserve the final 64 KB for configuration and Bluetooth pairing storage.
if(BLUEBRIDGE_LITE)
  set(BB_CONFIG_FLASH_START 0x101f0000)
else()
  set(BB_CONFIG_FLASH_START 0x103f0000)
endif()
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/bluebridge_flash_guard.ld"
  "ASSERT(__flash_binary_end <= ${BB_CONFIG_FLASH_START}, \"Firmware overlaps BlueBridge configuration storage\");\n")
target_link_options(mc_bluebridge PRIVATE
  "LINKER:-T,${CMAKE_CURRENT_BINARY_DIR}/bluebridge_flash_guard.ld")
pico_add_link_depend(mc_bluebridge "${CMAKE_CURRENT_BINARY_DIR}/bluebridge_flash_guard.ld")

pico_set_program_version(mc_bluebridge "${BLUEBRIDGE_FIRMWARE_VERSION}")

pico_enable_stdio_usb(mc_bluebridge 0)
pico_enable_stdio_uart(mc_bluebridge 0)
pico_add_extra_outputs(mc_bluebridge)
