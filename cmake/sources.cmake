# Sources of portable modules that a firmware library may compile into its own
# archive instead of linking jb::base. jhbase builds the same files into
# jb::base. JaszczurHAL includes this file, also where it has no jhbase targets
# (ESP-IDF components). JHBASE_HTTP_FILES_SOURCES need the server sources too.
# JHBASE_SOCKET_SOURCES use the sockets of lwIP with JB_SOCKET_LWIP defined and
# those of the operating system without it; jhbase builds them into jb::host.
get_filename_component(jb_sources_root "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
set(JHBASE_SHA256_SOURCES "${jb_sources_root}/src/sha256.c")
set(JHBASE_HTTP_SERVER_SOURCES "${jb_sources_root}/src/http_server.c")
set(JHBASE_HTTP_FILES_SOURCES "${jb_sources_root}/src/http_files.c")
set(JHBASE_WEBSOCKET_SOURCES "${jb_sources_root}/src/websocket.c" "${jb_sources_root}/src/utf8.c")
set(JHBASE_SOCKET_SOURCES "${jb_sources_root}/src/socket.c")
unset(jb_sources_root)
