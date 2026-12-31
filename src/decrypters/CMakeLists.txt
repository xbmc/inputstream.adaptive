set(SOURCES
  DrmEngine.cpp
  DrmFactory.cpp
  Helpers.cpp
  HelperPr.cpp
  HelperWv.cpp
)

set(HEADERS
  DrmEngine.h
  DrmEngineDefines.h
  DrmFactory.h
  Helpers.h
  HelperPr.h
  HelperWv.h
  IDecrypter.h
)

add_dir_sources(SOURCES HEADERS)

add_subdirectory(clearkey)
if(CORE_SYSTEM_NAME STREQUAL wasm)
  add_subdirectory(eme)
endif()
if(NOT CORE_SYSTEM_NAME STREQUAL ios AND NOT CORE_SYSTEM_NAME STREQUAL darwin_embedded AND
   NOT CORE_SYSTEM_NAME STREQUAL wasm)
  if(CORE_SYSTEM_NAME STREQUAL android)
    add_subdirectory(widevineandroid)
  else()
    add_subdirectory(widevine)
  endif()
endif()
