# Tests: one directory per module of the library. whole/ asks the same questions of all of them, support/ is what tests are written with.

# Android on ARM64 wants the TLS segment aligned to 64 bytes: see tls_align_fix.cpp.
if(CMAKE_SYSTEM_NAME STREQUAL "Android" AND CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
  add_library(qbuem_tls_fix OBJECT support/tls_align_fix.cpp)
  set(QBUEM_TLS_FIX $<TARGET_OBJECTS:qbuem_tls_fix>)
else()
  set(QBUEM_TLS_FIX "")
endif()

# test.hpp: what the tests are written with. It is tested itself, without test_main.cpp.
add_library(qbuem_test_main STATIC support/test.cpp support/test_main.cpp)
target_include_directories(qbuem_test_main PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/support)
target_link_libraries(qbuem_test_main PUBLIC Threads::Threads)
add_executable(qbuem_test_tests support/test_test.cpp support/test.cpp)
target_link_libraries(qbuem_test_tests PRIVATE Threads::Threads)
add_test(NAME qbuem_test_tests COMMAND qbuem_test_tests)

# qbuem_test(NAME sources... [LIBS more...]): the program qbuem_NAME_tests, or qbuem_tests if NAME is "main". One test for each program and
# not for each case, so that nothing has to run while it is built.
function(qbuem_test name)
  cmake_parse_arguments(ARG "" "" "LIBS;ONLY" ${ARGN})
  if(name STREQUAL "main")
    set(target qbuem_tests)
  else()
    set(target qbuem_${name}_tests)
  endif()
  if(NOT ARG_ONLY)
    set(ARG_ONLY qbuem-stack::qbuem) # ONLY: instead of all of the library
  endif()
  add_executable(${target} ${ARG_UNPARSED_ARGUMENTS} ${QBUEM_TLS_FIX})
  target_link_libraries(${target} PRIVATE ${ARG_ONLY} ${ARG_LIBS} qbuem_test_main)
  add_test(NAME ${target} COMMAND ${target})
endfunction()

# core
qbuem_test(small_things core/small_things_test.cpp)
qbuem_test(common_parts core/common_parts_test.cpp)
qbuem_test(cancel core/cancel_test.cpp)
qbuem_test(logger core/logger_test.cpp)
qbuem_test(core_tools core/core_tools_test.cpp)
qbuem_test(core_cov core/core_coverage_test.cpp)
qbuem_test(task core/task_test.cpp)
qbuem_test(tick_loop core/tick_loop_test.cpp)
qbuem_test(offload_drain core/offload_drain_test.cpp)
qbuem_test(infra tracing/tracing_test.cpp core/timer_wheel_test.cpp core/arena_test.cpp net/socket_addr_test.cpp)
qbuem_test(message_logger core/message_logger_test.cpp)
qbuem_test(io_uring_transfer core/io_uring_transfer_test.cpp)
qbuem_test(reactor_conformance core/reactor_conformance_test.cpp)
qbuem_test(team core/team_test.cpp)
qbuem_test(for_all core/for_all_test.cpp)

# channel
qbuem_test(batch_channel channel/batch_channel_test.cpp)
qbuem_test(channel_wake channel/channel_wake_test.cpp)

# pipeline
qbuem_test(ext pipeline/static_pipeline_integration_test.cpp pipeline/resilience_test.cpp)
qbuem_test(stage_fn pipeline/stage_fn_test.cpp)
qbuem_test(stage_step pipeline/stage_step_test.cpp)
qbuem_test(pipeline_guide pipeline/pipeline_guide_test.cpp)
qbuem_test(pipeline_topology pipeline/pipeline_topology_test.cpp)
qbuem_test(pipeline_actions_cov pipeline/pipeline_actions_coverage_test.cpp)
qbuem_test(pipeline_strain pipeline/pipeline_strain_test.cpp)
qbuem_test(pipeline_join pipeline/pipeline_join_test.cpp)
qbuem_test(signals pipeline/signals_test.cpp)
qbuem_test(action_lifetime pipeline/action_lifetime_test.cpp)
qbuem_test(pipeline_advanced pipeline/pipeline_advanced_test.cpp)
qbuem_test(canary_scatter pipeline/canary_test.cpp pipeline/scatter_gather_test.cpp)
qbuem_test(pipeline_ipc pipeline/pipeline_ipc_test.cpp)
qbuem_test(ordered_action pipeline/ordered_action_test.cpp)

# msg
qbuem_test(msg_wire msg/msg_wire_test.cpp)
qbuem_test(msg_inbox msg/msg_inbox_test.cpp)
qbuem_test(msg_link msg/msg_link_test.cpp)
qbuem_test(msg_blob msg/msg_blob_test.cpp)
qbuem_test(msg_strain msg/msg_strain_test.cpp)
qbuem_test(msg_chaos msg/msg_chaos_test.cpp)
qbuem_test(msg_jobs msg/msg_jobs_test.cpp)
qbuem_test(msg_retry msg/msg_retry_test.cpp)
qbuem_test(msg_spread msg/msg_spread_test.cpp)

# shm
qbuem_test(shm shm/shm_broadcast_test.cpp shm/shm_byte_channel_test.cpp shm/shm_call_test.cpp shm/shm_channel_test.cpp shm/shm_killed_makers_test.cpp)

# net
qbuem_test(datagram net/datagram_test.cpp)
qbuem_test(rudp net/rudp_test.cpp)
qbuem_test(net_cov net/net_coverage_test.cpp)
qbuem_test(accept_loop net/accept_loop_test.cpp)

# io
qbuem_test(file io/file_test.cpp)
qbuem_test(io_cov io/io_coverage_test.cpp)
qbuem_test(scattered_span io/scattered_span_test.cpp ONLY qbuem-stack::io)

# http
qbuem_test(fetch http/fetch_test.cpp)
qbuem_test(util http/url_test.cpp http/codec_test.cpp io/io_buf_test.cpp)
qbuem_test(codec_cov http/codec_coverage_test.cpp)
qbuem_test(server_e2e http/server_e2e_test.cpp)
qbuem_test(http2 http/http2_test.cpp)
qbuem_test(grpc http/grpc_test.cpp)
qbuem_test(hpack http/hpack_test.cpp)
qbuem_test(ws_server http/ws_server_test.cpp)
qbuem_test(app_ws http/app_ws_test.cpp)
qbuem_test(http_connection http/http_connection_test.cpp)
qbuem_test(template_config http/template_config_test.cpp)
qbuem_test(middleware http/http_middleware_test.cpp)
qbuem_test(http_parser_reference http/http_parser_reference_test.cpp)
qbuem_test(app http/app_test.cpp)

# middleware
qbuem_test(middleware_cov middleware/middleware_coverage_test.cpp)
qbuem_test(rs256_jwt middleware/rs256_jwt_test.cpp)
qbuem_test(quota middleware/quota_test.cpp)
qbuem_test(auth middleware/auth_test.cpp)
qbuem_test(middleware_rules middleware/middleware_rules_test.cpp)

# crypto
qbuem_test(crypto crypto/crypto_primitives_test.cpp)
qbuem_test(crypto_depth_cov crypto/crypto_depth_coverage_test.cpp)
qbuem_test(v12_additions crypto/secretbox_and_buffers_test.cpp)
qbuem_test(rsa_verify crypto/rsa_verify_test.cpp)

# buf
qbuem_test(buf_model buf/buf_model_test.cpp)
qbuem_test(buf_cov buf/buf_coverage_test.cpp)
qbuem_test(grid_spatial buf/grid_spatial_test.cpp)

# db
qbuem_test(v14 db/db_value_test.cpp db/db_coverage_test.cpp)
qbuem_test(connection_pool db/connection_pool_test.cpp)
qbuem_test(enhancement db/lockfree_pool_test.cpp)
qbuem_test(db_cov db/db_coverage_test.cpp)

# tracing
qbuem_test(config_tracing_cov tracing/config_tracing_coverage_test.cpp)
qbuem_test(tracing_rules tracing/tracing_rules_test.cpp)
qbuem_test(otlp_exporter tracing/otlp_exporter_test.cpp)

# accel
qbuem_test(accel accel/accel_files_test.cpp accel/accel_results_test.cpp accel/accel_test.cpp LIBS qbuem-stack::accel)
target_include_directories(qbuem_accel_tests PRIVATE ${PROJECT_SOURCE_DIR}/src/accel) # protobuf.hpp, to write files
qbuem_test(accel_engine accel/accel_engine_test.cpp LIBS qbuem-stack::accel)

# video
qbuem_test(video_detect video/video_detect_test.cpp LIBS qbuem-stack::video-detect)
qbuem_test(video
    video/video_live_test.cpp
    video/video_record_test.cpp
    video/video_test.cpp
    video/video_web_test.cpp
    ONLY qbuem-stack::video-web)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  qbuem_test(video_v4l2 video/video_v4l2_test.cpp ONLY qbuem-stack::video)
elseif(APPLE)
  set(_media "-framework Foundation" "-framework AVFoundation" "-framework CoreMedia" "-framework CoreVideo")
  qbuem_test(video_camera video/video_camera_test.mm ONLY qbuem-stack::video LIBS ${_media})
  qbuem_test(video_movie video/video_movie_test.mm ONLY qbuem-stack::video LIBS ${_media} "-framework VideoToolbox")
  set_source_files_properties(video/video_camera_test.mm video/video_movie_test.mm PROPERTIES COMPILE_OPTIONS -fobjc-arc)
  set_target_properties(qbuem_video_camera_tests qbuem_video_movie_tests PROPERTIES OBJCXX_STANDARD 23 OBJCXX_STANDARD_REQUIRED ON)
endif()

# whole
qbuem_test(main
    core/reactor_test.cpp
    core/dispatcher_post_test.cpp
    http/http_test.cpp
    pipeline/pipeline_test.cpp
    pipeline/pipeline_integration_test.cpp
    channel/arena_channel_test.cpp
    core/coroutine_context_test.cpp)
qbuem_test(failing_system whole/failing_system_test.cpp LIBS ${CMAKE_DL_LIBS})
qbuem_test(no_memory whole/no_memory_test.cpp)
qbuem_test(out_of_files whole/out_of_files_test.cpp)
qbuem_test(kept_memory whole/kept_memory_test.cpp)
qbuem_test(bad_network whole/bad_network_test.cpp)
qbuem_test(wrong_bit whole/wrong_bit_test.cpp)
qbuem_test(seldom_used whole/seldom_used_test.cpp)
qbuem_test(lifecycle whole/lifecycle_test.cpp)
qbuem_test(lifecycle_features whole/lifecycle_features_test.cpp LIBS qbuem-stack::video)
qbuem_test(run_ahead whole/run_ahead_test.cpp)
qbuem_test(concurrent whole/concurrent_test.cpp buf/concurrent_hash_map_test.cpp)
qbuem_test(devices whole/devices_test.cpp LIBS ${CMAKE_DL_LIBS})
qbuem_test(allocation whole/allocation_test.cpp)
qbuem_test(coverage
    net/net_loopback_test.cpp
    middleware/jwt_verify_test.cpp
    http/router_test.cpp
    buf/buf_pools_test.cpp
    io/io_buffers_test.cpp
    middleware/middleware_extra_test.cpp
    buf/inplace_function_test.cpp)
# By itself router_test.cpp includes src/http/*.cpp.
target_compile_definitions(qbuem_coverage_tests PRIVATE QBUEM_ROUTER_TEST_LINK_LIB)
qbuem_test(all_strain whole/all_strain_test.cpp)
qbuem_test(failing_media whole/failing_media_test.cpp ONLY qbuem-stack::video qbuem-stack::accel LIBS ${CMAKE_DL_LIBS})
if(APPLE)
  target_link_libraries(qbuem_failing_media_tests PRIVATE "-framework CoreVideo" "-framework CoreFoundation")
endif()

# Goes on for hours, see tool/soak.py. No test for CTest.
add_executable(qbuem_soak whole/soak.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_soak PRIVATE qbuem-stack::qbuem)

# HTTP conformance with h2spec and curl
add_subdirectory(conformance)
