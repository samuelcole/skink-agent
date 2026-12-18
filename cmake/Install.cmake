install(TARGETS skink-agent RUNTIME_DEPENDENCY_SET agent-libraries
  RUNTIME DESTINATION bin COMPONENT Agent)
if(WIN32)
  if(POLICY CMP0207)
    cmake_policy(SET CMP0207 NEW)
  endif()
  # Older CMake versions report mixed separators for Windows system paths.
  # Keep unrelated DLLs left by earlier builds out of the package.
  install(RUNTIME_DEPENDENCY_SET agent-libraries
    PRE_EXCLUDE_REGEXES "^api-ms-" "^ext-ms-"
    POST_EXCLUDE_REGEXES [=[.*[/\\][Ss][Yy][Ss][Tt][Ee][Mm]32[/\\].*]=]
    RUNTIME DESTINATION bin COMPONENT Agent)
endif()
