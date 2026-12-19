include("${CMAKE_CURRENT_LIST_DIR}/WindowsRuntime.cmake")
install(FILES ${A11_WINDOWS_CRT_LIBRARIES}
        DESTINATION a11 COMPONENT python)
install(FILES ${A11_WINDOWS_CRT_LIBRARIES}
        DESTINATION pybind11_abseil COMPONENT python)

install(DIRECTORY "${A11_DEPS_PREFIX}/share/licenses/a11/"
        DESTINATION a11/licenses COMPONENT python OPTIONAL)
file(GLOB A11_VCPKG_NOTICES "${A11_DEPS_PREFIX}/share/*/copyright")
foreach(A11_NOTICE IN LISTS A11_VCPKG_NOTICES)
    get_filename_component(A11_NOTICE_DIRECTORY "${A11_NOTICE}" DIRECTORY)
    get_filename_component(A11_NOTICE_PACKAGE "${A11_NOTICE_DIRECTORY}" NAME)
    install(FILES "${A11_NOTICE}" DESTINATION a11/licenses/vcpkg
            RENAME "${A11_NOTICE_PACKAGE}.txt" COMPONENT python)
endforeach()
foreach(A11_PACKAGE IN ITEMS abseil-cpp opentelemetry-cpp re2 highway
        pybind11 pybind11_abseil libdatachannel)
    FetchContent_GetProperties(${A11_PACKAGE})
    set(A11_PACKAGE_DIRECTORY "${${A11_PACKAGE}_SOURCE_DIR}")
    foreach(A11_NOTICE_NAME IN ITEMS LICENSE LICENSE.txt LICENSE.md NOTICE COPYING)
        if(EXISTS "${A11_PACKAGE_DIRECTORY}/${A11_NOTICE_NAME}")
            install(FILES "${A11_PACKAGE_DIRECTORY}/${A11_NOTICE_NAME}"
                    DESTINATION "a11/licenses/${A11_PACKAGE}" COMPONENT python)
        endif()
    endforeach()
endforeach()
if(libdatachannel_SOURCE_DIR)
    foreach(A11_PACKAGE IN ITEMS libjuice usrsctp plog)
        foreach(A11_NOTICE_NAME IN ITEMS LICENSE LICENSE.md)
            if(EXISTS "${libdatachannel_SOURCE_DIR}/deps/${A11_PACKAGE}/${A11_NOTICE_NAME}")
                install(FILES "${libdatachannel_SOURCE_DIR}/deps/${A11_PACKAGE}/${A11_NOTICE_NAME}"
                        DESTINATION "a11/licenses/${A11_PACKAGE}" COMPONENT python)
            endif()
        endforeach()
    endforeach()
endif()
