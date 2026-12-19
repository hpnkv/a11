get_filename_component(_a11_nghttp2_prefix "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
find_library(_a11_nghttp2_library NAMES nghttp2_static nghttp2
  PATHS "${_a11_nghttp2_prefix}/lib" NO_DEFAULT_PATH REQUIRED)
if(NOT TARGET nghttp2::nghttp2_static)
  add_library(nghttp2::nghttp2_static STATIC IMPORTED)
  set_target_properties(nghttp2::nghttp2_static PROPERTIES
    IMPORTED_LOCATION "${_a11_nghttp2_library}"
    INTERFACE_INCLUDE_DIRECTORIES "${_a11_nghttp2_prefix}/include"
    INTERFACE_COMPILE_DEFINITIONS NGHTTP2_STATICLIB)
endif()
unset(_a11_nghttp2_prefix)
unset(_a11_nghttp2_library CACHE)
