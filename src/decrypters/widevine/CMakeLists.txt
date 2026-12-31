set(SOURCES
  WVCencSingleSampleDecrypter.cpp
  WVCdmAdapter.cpp
  CdmFixedBuffer.cpp
  WVDecrypter.cpp
  CdmTypeConversion.cpp
  WVDecryptWorkers.cpp
)

set(HEADERS
  WVCencSingleSampleDecrypter.h
  WVCdmAdapter.h
  CdmFixedBuffer.h
  WVDecrypter.h
  CdmTypeConversion.h
  WVDecryptWorkers.h
)

add_dir_sources(SOURCES HEADERS)

# Native CDM library
add_dependency(cdm_library lib/cdm)
