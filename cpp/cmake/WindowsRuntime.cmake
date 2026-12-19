include_guard()

# App-local deployment keeps wheels independent of a machine-wide VC runtime.
set(A11_WINDOWS_REDIST_ROOT "$ENV{VCToolsRedistDir}" CACHE PATH
    "Visual C++ redistributable directory from the selected toolchain")
cmake_path(CONVERT "${A11_WINDOWS_REDIST_ROOT}" TO_CMAKE_PATH_LIST
           A11_WINDOWS_REDIST_ROOT NORMALIZE)
file(GLOB A11_WINDOWS_CRT_DIRECTORIES LIST_DIRECTORIES TRUE
     "${A11_WINDOWS_REDIST_ROOT}/${A11_WINDOWS_ARCHITECTURE}/Microsoft.VC*.CRT")
list(LENGTH A11_WINDOWS_CRT_DIRECTORIES A11_WINDOWS_CRT_COUNT)
if(NOT A11_WINDOWS_CRT_COUNT EQUAL 1)
    message(FATAL_ERROR "Select one Visual C++ redistributable directory with A11_WINDOWS_REDIST_ROOT")
endif()
list(GET A11_WINDOWS_CRT_DIRECTORIES 0 A11_WINDOWS_CRT_DIRECTORY)
set(A11_WINDOWS_CRT_NAMES msvcp140.dll msvcp140_atomic_wait.dll vcruntime140.dll)
if(A11_WINDOWS_ARCHITECTURE STREQUAL "x64")
    list(APPEND A11_WINDOWS_CRT_NAMES vcruntime140_1.dll)
endif()
set(A11_WINDOWS_CRT_LIBRARIES)
foreach(A11_RUNTIME_NAME IN LISTS A11_WINDOWS_CRT_NAMES)
    if(NOT EXISTS "${A11_WINDOWS_CRT_DIRECTORY}/${A11_RUNTIME_NAME}")
        message(FATAL_ERROR "Missing redistributable runtime: ${A11_RUNTIME_NAME}")
    endif()
    list(APPEND A11_WINDOWS_CRT_LIBRARIES "${A11_WINDOWS_CRT_DIRECTORY}/${A11_RUNTIME_NAME}")
endforeach()
