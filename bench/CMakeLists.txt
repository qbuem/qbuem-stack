# Benchmarks. `cmake --build build --target run_bench` runs all of them, one after the other.
set(programs "")
foreach(name IN ITEMS http_parser router arena channel pipeline grid callback basics crypto shm latency stages parts network web io more request server)
    add_executable(bench_${name} bench_${name}.cpp)
    target_link_libraries(bench_${name} PRIVATE qbuem-stack::qbuem)
    list(APPEND programs bench_${name})
endforeach()
target_link_libraries(bench_basics PRIVATE qbuem_json::qbuem_json) # for EntityRouter
if(TARGET qbuem-stack::tls)
    add_executable(bench_tls bench_tls.cpp)
    target_link_libraries(bench_tls PRIVATE qbuem-stack::qbuem qbuem-stack::tls)
    list(APPEND programs bench_tls)
endif()

set(commands "")
foreach(program IN LISTS programs)
    list(APPEND commands COMMAND ${program})
endforeach()
add_custom_target(run_bench ${commands} DEPENDS ${programs} USES_TERMINAL)
