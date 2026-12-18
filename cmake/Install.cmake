install(TARGETS skink-agent RUNTIME DESTINATION bin COMPONENT Agent)
if(WIN32)
  # vcpkg copies libcurl and its transitive dependencies next to the target.
  install(CODE [[
    file(GLOB dlls "$<TARGET_FILE_DIR:skink-agent>/*.dll")
    if(dlls)
      file(INSTALL ${dlls} DESTINATION "${CMAKE_INSTALL_PREFIX}/bin")
    endif()
  ]] COMPONENT Agent)
endif()
