if(CONFIG_FAULT_CAPTURE)
  zephyr_library()
  zephyr_library_sources(fault_capture.c)
endif()
