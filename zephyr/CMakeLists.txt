# Copyright (c) 2020 Bang & Olufsen a/s
# SPDX-License-Identifier: MIT

if(CONFIG_HDLCPP)
  zephyr_include_directories(${ZEPHYR_CURRENT_MODULE_DIR}/include)
  zephyr_compile_definitions(
    HDLCPP_MAX_ADDRESSES=${CONFIG_HDLCPP_MAX_ADDRESSES}
    HDLCPP_BLOCKING=$<IF:$<BOOL:${CONFIG_HDLCPP_BLOCKING}>,1,0>
  )
endif()
