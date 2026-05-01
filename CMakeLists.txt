cmake_minimum_required(VERSION 3.0...3.10)

PROJECT(icwmp C)

option(ICWMP_ENABLE_ACS_DISCOVERY_OVER_PPPOE "Enable PPPoE ACS discovery tool" ON)

add_subdirectory(bbf_plugin)
add_subdirectory(src)

if(ICWMP_ENABLE_ACS_DISCOVERY_OVER_PPPOE)
  add_subdirectory(tool)
endif()

