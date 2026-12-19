if(NOT WIN32 OR NOT A11_BUILD_FLOW_ACTIONS)
  return()
endif()
set(_a11_mxc_offline OFF)
if(NOT A11_FETCH_MISSING_DEPS)
  set(_a11_mxc_offline ON)
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_LIST_DIR}/../../scripts/bootstrap_windows_mxc.ps1"
    "${CMAKE_CURRENT_LIST_DIR}/../../scripts/patches/mxc-external-process-enforcement.patch")
execute_process(
  COMMAND "${CMAKE_COMMAND}" -E env --unset=PSModulePath
          powershell -NoProfile -NonInteractive -ExecutionPolicy Bypass
          -File "${CMAKE_CURRENT_LIST_DIR}/../../scripts/bootstrap_windows_mxc.ps1"
          -Prefix "${A11_DEPS_PREFIX}" -Architecture "${A11_WINDOWS_ARCHITECTURE}"
          -NoDownload "${_a11_mxc_offline}" -Jobs "${A11_DEPS_JOBS}"
  RESULT_VARIABLE a11_mxc_result)
if(NOT a11_mxc_result EQUAL 0)
  message(FATAL_ERROR "Windows ProcessContainer provisioning failed: ${a11_mxc_result}")
endif()
set(A11_MXC_LIBRARY "${A11_DEPS_PREFIX}/lib/mxc_ffi.lib")
target_sources(a11_flow_actions PRIVATE sdk/flow/actions/sandbox_windows.cc
    sdk/flow/actions/sandbox_windows.h)
target_link_libraries(a11_flow_actions PRIVATE
    "$<BUILD_INTERFACE:${A11_MXC_LIBRARY}>"
    "$<INSTALL_INTERFACE:$<INSTALL_PREFIX>/${CMAKE_INSTALL_LIBDIR}/a11/deps/mxc_ffi.lib>"
    ntdll.lib Advapi32.lib Userenv.lib Bcrypt.lib Crypt32.lib Ncrypt.lib
    Secur32.lib Ws2_32.lib Iphlpapi.lib User32.lib Wtsapi32.lib
    Ole32.lib Oleaut32.lib Shell32.lib Shlwapi.lib Propsys.lib RuntimeObject.lib)
install(FILES "${A11_MXC_LIBRARY}" DESTINATION "${CMAKE_INSTALL_LIBDIR}/a11/deps")
