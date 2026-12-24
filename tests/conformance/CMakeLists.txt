# The server for run.sh. Not a test of its own: run.sh needs h2spec, curl and h2load.
add_executable(qbuem_conformance_server server.cpp)
target_link_libraries(qbuem_conformance_server PRIVATE qbuem)
