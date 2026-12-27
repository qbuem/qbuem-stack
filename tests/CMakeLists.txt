# ============================================================================
# qbuem-stack unit tests
# ============================================================================

# Android on ARM64 wants the TLS segment aligned to 64 bytes: see tls_align_fix.cpp.
if(CMAKE_SYSTEM_NAME STREQUAL "Android" AND CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
  add_library(qbuem_tls_fix OBJECT ${CMAKE_CURRENT_SOURCE_DIR}/tls_align_fix.cpp)
  set(QBUEM_TLS_FIX $<TARGET_OBJECTS:qbuem_tls_fix>)
else()
  set(QBUEM_TLS_FIX "")
endif()

# test.hpp: what the tests are written with. It is tested itself, without test_main.cpp.
add_library(qbuem_test_main STATIC test.cpp test_main.cpp)
target_include_directories(qbuem_test_main PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(qbuem_test_main PUBLIC Threads::Threads)
add_executable(qbuem_test_tests test_test.cpp test.cpp)
target_link_libraries(qbuem_test_tests PRIVATE Threads::Threads)
add_test(NAME qbuem_test_tests COMMAND qbuem_test_tests)

# ── Core + HTTP + Pipeline tests ─────────────────────────────────────────────
add_executable(qbuem_tests
    # Layer 0-1: Core IO
    reactor_test.cpp
    dispatcher_post_test.cpp
    # Layer 2: HTTP
    http_test.cpp
    # Layer 6: Pipeline
    pipeline_test.cpp
    pipeline_integration_test.cpp
    arena_channel_test.cpp
    coroutine_context_test.cpp
    ${QBUEM_TLS_FIX}
)
target_link_libraries(qbuem_tests
    PRIVATE
    qbuem-stack::qbuem
    qbuem_test_main
)

# ── Pipeline extensions + Resilience tests ───────────────────────────────────
# Separate executable to avoid test suite name collision with pipeline_integration_test.cpp
add_executable(qbuem_ext_tests
    static_pipeline_integration_test.cpp
    resilience_test.cpp
    ${QBUEM_TLS_FIX}
)
target_link_libraries(qbuem_ext_tests
    PRIVATE
    qbuem-stack::qbuem
    qbuem_test_main
)

# ── v1.4.0: DB Abstraction tests ─────────────────────────────
add_executable(qbuem_v14_tests
    db_value_test.cpp
    db_coverage_test.cpp
    ${QBUEM_TLS_FIX}
)
target_link_libraries(qbuem_v14_tests
    PRIVATE
    qbuem-stack::qbuem
    qbuem_test_main
)

add_executable(qbuem_msg_wire_tests msg_wire_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_msg_wire_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_msg_wire_tests COMMAND qbuem_msg_wire_tests)
add_executable(qbuem_msg_inbox_tests msg_inbox_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_msg_inbox_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_msg_inbox_tests COMMAND qbuem_msg_inbox_tests)
add_executable(qbuem_msg_link_tests msg_link_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_msg_link_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_msg_link_tests COMMAND qbuem_msg_link_tests)
add_executable(qbuem_msg_blob_tests msg_blob_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_msg_blob_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_msg_blob_tests COMMAND qbuem_msg_blob_tests)
add_executable(qbuem_msg_strain_tests msg_strain_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_msg_strain_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_msg_strain_tests COMMAND qbuem_msg_strain_tests)
add_executable(qbuem_msg_chaos_tests msg_chaos_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_msg_chaos_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_msg_chaos_tests COMMAND qbuem_msg_chaos_tests)
add_executable(qbuem_msg_jobs_tests msg_jobs_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_msg_jobs_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_msg_jobs_tests COMMAND qbuem_msg_jobs_tests)

add_executable(qbuem_connection_pool_tests connection_pool_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_connection_pool_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_connection_pool_tests COMMAND qbuem_connection_pool_tests)

add_executable(qbuem_stage_fn_tests stage_fn_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_stage_fn_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_stage_fn_tests COMMAND qbuem_stage_fn_tests)

add_executable(qbuem_stage_step_tests stage_step_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_stage_step_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_stage_step_tests COMMAND qbuem_stage_step_tests)

add_executable(qbuem_small_things_tests small_things_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_small_things_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_small_things_tests COMMAND qbuem_small_things_tests)

add_executable(qbuem_failing_system_tests failing_system_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_failing_system_tests PRIVATE qbuem-stack::qbuem qbuem_test_main ${CMAKE_DL_LIBS})
add_test(NAME qbuem_failing_system_tests COMMAND qbuem_failing_system_tests)

add_executable(qbuem_no_memory_tests no_memory_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_no_memory_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_no_memory_tests COMMAND qbuem_no_memory_tests)

add_executable(qbuem_msg_retry_tests msg_retry_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_msg_retry_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_msg_retry_tests COMMAND qbuem_msg_retry_tests)

# Goes on for hours, see tool/soak.py. No test for CTest.
add_executable(qbuem_soak soak.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_soak PRIVATE qbuem-stack::qbuem)

if(TARGET qbuem-stack::video)
    add_executable(qbuem_failing_media_tests failing_media_test.cpp ${QBUEM_TLS_FIX})
    target_link_libraries(qbuem_failing_media_tests PRIVATE qbuem-stack::video qbuem-stack::accel qbuem_test_main ${CMAKE_DL_LIBS})
    if(APPLE)
        target_link_libraries(qbuem_failing_media_tests PRIVATE "-framework CoreVideo" "-framework CoreFoundation")
    endif()
    add_test(NAME qbuem_failing_media_tests COMMAND qbuem_failing_media_tests)
endif()

add_executable(qbuem_seldom_used_tests seldom_used_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_seldom_used_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_seldom_used_tests COMMAND qbuem_seldom_used_tests)

add_executable(qbuem_run_ahead_tests run_ahead_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_run_ahead_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_run_ahead_tests COMMAND qbuem_run_ahead_tests)

add_executable(qbuem_cancel_tests cancel_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_cancel_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_cancel_tests COMMAND qbuem_cancel_tests)

add_executable(qbuem_datagram_tests datagram_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_datagram_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_datagram_tests COMMAND qbuem_datagram_tests)

add_executable(qbuem_fetch_tests fetch_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_fetch_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_fetch_tests COMMAND qbuem_fetch_tests)

add_executable(qbuem_accel_tests accel_files_test.cpp accel_results_test.cpp accel_test.cpp ${QBUEM_TLS_FIX})
target_include_directories(qbuem_accel_tests PRIVATE ${PROJECT_SOURCE_DIR}/src/accel) # protobuf.hpp, to write files
target_link_libraries(qbuem_accel_tests PRIVATE qbuem-stack::qbuem qbuem-stack::accel qbuem_test_main)
add_test(NAME qbuem_accel_tests COMMAND qbuem_accel_tests)
add_executable(qbuem_video_detect_tests video_detect_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_video_detect_tests PRIVATE qbuem-stack::qbuem qbuem-stack::video-detect qbuem_test_main)
add_test(NAME qbuem_video_detect_tests COMMAND qbuem_video_detect_tests)

add_executable(qbuem_accel_engine_tests accel_engine_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_accel_engine_tests PRIVATE qbuem-stack::qbuem qbuem-stack::accel qbuem_test_main)
add_test(NAME qbuem_accel_engine_tests COMMAND qbuem_accel_engine_tests)

add_executable(qbuem_video_tests video_live_test.cpp video_record_test.cpp video_test.cpp video_web_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_video_tests PRIVATE qbuem-stack::video-web qbuem_test_main)
add_test(NAME qbuem_video_tests COMMAND qbuem_video_tests)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(qbuem_video_v4l2_tests video_v4l2_test.cpp ${QBUEM_TLS_FIX})
    target_link_libraries(qbuem_video_v4l2_tests PRIVATE qbuem-stack::video qbuem_test_main)
    add_test(NAME qbuem_video_v4l2_tests COMMAND qbuem_video_v4l2_tests)
elseif(APPLE)
    add_executable(qbuem_video_camera_tests video_camera_test.mm ${QBUEM_TLS_FIX})
    set_source_files_properties(video_camera_test.mm PROPERTIES COMPILE_OPTIONS -fobjc-arc)
    set_target_properties(qbuem_video_camera_tests PROPERTIES OBJCXX_STANDARD 23 OBJCXX_STANDARD_REQUIRED ON)
    target_link_libraries(qbuem_video_camera_tests PRIVATE qbuem-stack::video qbuem_test_main "-framework Foundation"
                          "-framework AVFoundation" "-framework CoreMedia" "-framework CoreVideo")
    add_test(NAME qbuem_video_camera_tests COMMAND qbuem_video_camera_tests)
    add_executable(qbuem_video_movie_tests video_movie_test.mm ${QBUEM_TLS_FIX})
    set_source_files_properties(video_movie_test.mm PROPERTIES COMPILE_OPTIONS -fobjc-arc)
    set_target_properties(qbuem_video_movie_tests PROPERTIES OBJCXX_STANDARD 23 OBJCXX_STANDARD_REQUIRED ON)
    target_link_libraries(qbuem_video_movie_tests PRIVATE qbuem-stack::video qbuem_test_main "-framework Foundation"
        "-framework AVFoundation" "-framework CoreMedia" "-framework CoreVideo" "-framework VideoToolbox")
    add_test(NAME qbuem_video_movie_tests COMMAND qbuem_video_movie_tests)
endif()

add_executable(qbuem_logger_tests logger_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_logger_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_logger_tests COMMAND qbuem_logger_tests)

add_executable(qbuem_core_tools_tests core_tools_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_core_tools_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_core_tools_tests COMMAND qbuem_core_tools_tests)

add_executable(qbuem_buf_model_tests buf_model_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_buf_model_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_buf_model_tests COMMAND qbuem_buf_model_tests)

add_executable(qbuem_file_tests file_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_file_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_file_tests COMMAND qbuem_file_tests)

add_executable(qbuem_rudp_tests rudp_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_rudp_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_rudp_tests COMMAND qbuem_rudp_tests)

# ── Crypto primitives: SHA, HMAC, Base64, PBKDF2, HKDF, ChaCha20-Poly1305, AES-GCM
add_executable(qbuem_crypto_tests
    crypto_primitives_test.cpp
    ${QBUEM_TLS_FIX}
)
target_link_libraries(qbuem_crypto_tests
    PRIVATE
    qbuem-stack::qbuem
    qbuem_test_main
)

# ── LockFreeConnectionPool + FutexSync tests ──────────────────
add_executable(qbuem_enhancement_tests
    enhancement_test.cpp
    ${QBUEM_TLS_FIX}
)
target_link_libraries(qbuem_enhancement_tests
    PRIVATE
    qbuem-stack::qbuem
    qbuem_test_main
)

# ── Pipeline Guide: pattern & recipe integration tests ───────────────────────
add_executable(qbuem_pipeline_guide_tests
    pipeline_guide_test.cpp
    ${QBUEM_TLS_FIX}
)
target_link_libraries(qbuem_pipeline_guide_tests
    PRIVATE
    qbuem-stack::qbuem
    qbuem_test_main
)

# ── URL / Codec / IO Buffer tests ─────────────────────────────────────────────
add_executable(qbuem_util_tests
    url_test.cpp
    codec_test.cpp
    io_buf_test.cpp
    ${QBUEM_TLS_FIX}
)
target_link_libraries(qbuem_util_tests
    PRIVATE
    qbuem-stack::qbuem
    qbuem_test_main
)

# ── scattered_span + IOVec<N> tests (uses qbuem-stack::io, not umbrella) ──────
add_executable(qbuem_scattered_span_tests
    scattered_span_test.cpp
    ${QBUEM_TLS_FIX}
)
target_link_libraries(qbuem_scattered_span_tests
    PRIVATE
    qbuem-stack::io
    qbuem_test_main
)
add_test(NAME qbuem_scattered_span_tests COMMAND qbuem_scattered_span_tests)

# ── Pipeline topology: Static / Dynamic(hot-swap+remove) / Graph(split+merge) ──
add_executable(qbuem_pipeline_topology_tests
    pipeline_topology_test.cpp
    ${QBUEM_TLS_FIX}
)
target_link_libraries(qbuem_pipeline_topology_tests
    PRIVATE
    qbuem-stack::qbuem
    qbuem_test_main
)
add_test(NAME qbuem_pipeline_topology_tests COMMAND qbuem_pipeline_topology_tests)

# ── Per-module coverage suites (2026-06-15): config/tracing, codec, buf, net, io,
#    crypto-depth, pipeline-actions, middleware, core, db (~475 tests) ───────────
foreach(cov
    config_tracing  codec  buf  net  io
    crypto_depth  pipeline_actions  middleware  core  db)
    add_executable(qbuem_${cov}_cov_tests ${cov}_coverage_test.cpp ${QBUEM_TLS_FIX})
    target_link_libraries(qbuem_${cov}_cov_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
    add_test(NAME qbuem_${cov}_cov_tests COMMAND qbuem_${cov}_cov_tests)
endforeach()

# ── Server + fetch + WebSocket end-to-end (loopback / socketpair / byte-level) ──
add_executable(qbuem_server_e2e_tests server_e2e_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_server_e2e_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_server_e2e_tests COMMAND qbuem_server_e2e_tests)

# ── Channels, pools and the hash map, used by several threads ─────────────────
add_executable(qbuem_concurrent_tests concurrent_test.cpp concurrent_hash_map_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_concurrent_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_concurrent_tests COMMAND qbuem_concurrent_tests)

# ── Task and Dispatcher ───────────────────────────────────────────────────────
add_executable(qbuem_task_tests task_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_task_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_task_tests COMMAND qbuem_task_tests)

# ── HTTP/2 ────────────────────────────────────────────────────────────────────
add_executable(qbuem_http2_tests http2_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_http2_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_http2_tests COMMAND qbuem_http2_tests)

add_executable(qbuem_grpc_tests grpc_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_grpc_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_grpc_tests COMMAND qbuem_grpc_tests)

# ── HTTP/2 ────────────────────────────────────────────────────────────────────
add_executable(qbuem_hpack_tests hpack_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_hpack_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_hpack_tests COMMAND qbuem_hpack_tests)

# ── Pipelines under load, while they change and when things go wrong ───────────
add_executable(qbuem_pipeline_strain_tests pipeline_strain_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_pipeline_strain_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_pipeline_strain_tests COMMAND qbuem_pipeline_strain_tests)

add_executable(qbuem_pipeline_join_tests pipeline_join_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_pipeline_join_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_pipeline_join_tests COMMAND qbuem_pipeline_join_tests)

add_executable(qbuem_signals_tests signals_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_signals_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_signals_tests COMMAND qbuem_signals_tests)

add_executable(qbuem_devices_tests devices_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_devices_tests PRIVATE qbuem-stack::qbuem qbuem_test_main ${CMAKE_DL_LIBS})
add_test(NAME qbuem_devices_tests COMMAND qbuem_devices_tests)

# ── AcceptLoop and Task ───────────────────────────────────────────────────────
add_executable(qbuem_accept_loop_tests accept_loop_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_accept_loop_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_accept_loop_tests COMMAND qbuem_accept_loop_tests)

# ── High-level WsServer (handshake / framing / rooms / backpressure) ───────────
add_executable(qbuem_ws_server_tests ws_server_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_ws_server_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_ws_server_tests COMMAND qbuem_ws_server_tests)

# ── v1.2 high-level additions (secretbox / JWT / BufferedReader) ───────────────
add_executable(qbuem_v12_additions_tests v12_additions_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_v12_additions_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_v12_additions_tests COMMAND qbuem_v12_additions_tests)

# ── TickLoop (drift-free fixed-timestep + catch-up + metrics) ──────────────────
add_executable(qbuem_tick_loop_tests tick_loop_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_tick_loop_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_tick_loop_tests COMMAND qbuem_tick_loop_tests)

# ── App::ws() — WebSocket + HTTP on the same App/port (end-to-end) ─────────────
add_executable(qbuem_app_ws_tests app_ws_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_app_ws_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_app_ws_tests COMMAND qbuem_app_ws_tests)

# ── HTTP/1.x request framing + connection loop (parser unit + end-to-end) ──────
add_executable(qbuem_http_connection_tests http_connection_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_http_connection_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_http_connection_tests COMMAND qbuem_http_connection_tests)

# ── RS256 (RSASSA-PKCS1-v1.5 + SHA-256) signature verification ─────────────────
add_executable(qbuem_rsa_verify_tests rsa_verify_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_rsa_verify_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_rsa_verify_tests COMMAND qbuem_rsa_verify_tests)

# ── RS256 JWT + JWKS verifier (external-IdP token auth, end-to-end) ────────────
add_executable(qbuem_rs256_jwt_tests rs256_jwt_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_rs256_jwt_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_rs256_jwt_tests COMMAND qbuem_rs256_jwt_tests)

# ── Per-tenant quota middleware (SaaS multi-tenancy) ───────────────────────────
add_executable(qbuem_quota_tests quota_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_quota_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_quota_tests COMMAND qbuem_quota_tests)

# ── Templates, settings, tagged entities ───────────────────────────────────────
add_executable(qbuem_template_config_tests template_config_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_template_config_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_template_config_tests COMMAND qbuem_template_config_tests)

# ── Tracing against its rules, with many threads and strangers ────────────────
add_executable(qbuem_tracing_rules_tests tracing_rules_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_tracing_rules_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_tracing_rules_tests COMMAND qbuem_tracing_rules_tests)

# ── Tokens, limits per client and the other middlewares, against hostile input ─
add_executable(qbuem_auth_tests auth_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_auth_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_auth_tests COMMAND qbuem_auth_tests)

add_executable(qbuem_middleware_rules_tests middleware_rules_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_middleware_rules_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_middleware_rules_tests COMMAND qbuem_middleware_rules_tests)

# ── OTLP/JSON span exporter (off-process tracing) ──────────────────────────────
add_executable(qbuem_otlp_exporter_tests otlp_exporter_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_otlp_exporter_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_otlp_exporter_tests COMMAND qbuem_otlp_exporter_tests)

# ── OffloadPool + Dispatcher graceful drain (thread-management) ────────────────
add_executable(qbuem_offload_drain_tests offload_drain_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_offload_drain_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_offload_drain_tests COMMAND qbuem_offload_drain_tests)

# ── Action-wrapper teardown safety (destroy while workers in flight) ───────────
add_executable(qbuem_action_lifetime_tests action_lifetime_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_action_lifetime_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_action_lifetime_tests COMMAND qbuem_action_lifetime_tests)

# ── Tracing / Timer / Arena / AsyncLogger / SocketAddr tests ──────────────────
add_executable(qbuem_infra_tests
    tracing_test.cpp
    timer_wheel_test.cpp
    arena_test.cpp
    socket_addr_test.cpp
    ${QBUEM_TLS_FIX}
)
target_link_libraries(qbuem_infra_tests
    PRIVATE
    qbuem-stack::qbuem
    qbuem_test_main
)

# ── HTTP Middleware tests ──────────────────────────────────────────────────────
add_executable(qbuem_middleware_tests
    http_middleware_test.cpp
    ${QBUEM_TLS_FIX}
)
target_link_libraries(qbuem_middleware_tests
    PRIVATE
    qbuem-stack::qbuem
    qbuem_test_main
)

# ── Advanced Pipeline: Observability / Health / Saga / Checkpoint / Idempotency
add_executable(qbuem_pipeline_advanced_tests
    pipeline_advanced_test.cpp
    ${QBUEM_TLS_FIX}
)
target_link_libraries(qbuem_pipeline_advanced_tests
    PRIVATE
    qbuem-stack::qbuem
    qbuem_test_main
)

# ── SHMChannel + SHMBus functional tests ──────────────────────────────────────
add_executable(qbuem_shm_tests
    shm_broadcast_test.cpp
    shm_byte_channel_test.cpp
    shm_call_test.cpp
    shm_channel_test.cpp
    ${QBUEM_TLS_FIX}
)
target_link_libraries(qbuem_shm_tests
    PRIVATE
    qbuem-stack::qbuem
    qbuem_test_main
)

add_executable(qbuem_http_parser_reference_tests http_parser_reference_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_http_parser_reference_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_http_parser_reference_tests COMMAND qbuem_http_parser_reference_tests)
add_executable(qbuem_allocation_tests allocation_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_allocation_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_allocation_tests COMMAND qbuem_allocation_tests)
add_executable(qbuem_batch_channel_tests batch_channel_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_batch_channel_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_batch_channel_tests COMMAND qbuem_batch_channel_tests)

add_executable(qbuem_channel_wake_tests channel_wake_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_channel_wake_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_channel_wake_tests COMMAND qbuem_channel_wake_tests)

add_executable(qbuem_message_logger_tests message_logger_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_message_logger_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_message_logger_tests COMMAND qbuem_message_logger_tests)

# ── CanaryRouter + ScatterGatherAction / DebounceAction / ThrottleAction ──────
add_executable(qbuem_canary_scatter_tests
    canary_test.cpp
    scatter_gather_test.cpp
    ${QBUEM_TLS_FIX}
)
target_link_libraries(qbuem_canary_scatter_tests
    PRIVATE
    qbuem-stack::qbuem
    qbuem_test_main
)

# ── Pipeline <-> MessageBus IPC integration tests (with_source/with_sink) ─────
add_executable(qbuem_pipeline_ipc_tests
    pipeline_ipc_test.cpp
    ${QBUEM_TLS_FIX}
)
target_link_libraries(qbuem_pipeline_ipc_tests
    PRIVATE
    qbuem-stack::qbuem
    qbuem_test_main
)

# ── Expanded coverage (2026-06-14): net loopback, JWT verify+tamper, router,
#    buf pools (GenerationPool/ConcurrentHashMap/simd_erasure), io buffers,
#    content-type/body-encoder middleware. Authored + self-verified. ──────────
add_executable(qbuem_coverage_tests
    net_loopback_test.cpp
    jwt_verify_test.cpp
    router_test.cpp
    buf_pools_test.cpp
    io_buffers_test.cpp
    middleware_extra_test.cpp
    inplace_function_test.cpp
    ${QBUEM_TLS_FIX}
)
target_link_libraries(qbuem_coverage_tests
    PRIVATE
    qbuem-stack::qbuem
    qbuem_test_main
)
# router_test.cpp inline-#includes src/http/*.cpp for standalone self-verify;
# define this so it links the library instead (avoids duplicate symbols).
target_compile_definitions(qbuem_coverage_tests PRIVATE QBUEM_ROUTER_TEST_LINK_LIB)
add_test(NAME qbuem_coverage_tests COMMAND qbuem_coverage_tests)

# What every reactor of the platform must do, whichever it is.
add_executable(qbuem_io_uring_transfer_tests io_uring_transfer_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_io_uring_transfer_tests PRIVATE qbuem qbuem_test_main)
add_test(NAME qbuem_io_uring_transfer_tests COMMAND qbuem_io_uring_transfer_tests)
add_executable(qbuem_reactor_conformance_tests reactor_conformance_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_reactor_conformance_tests PRIVATE qbuem qbuem_test_main)
add_test(NAME qbuem_reactor_conformance_tests COMMAND qbuem_reactor_conformance_tests)

# Use add_test (not one for each case) to avoid running binaries at build
# time.  On ARM64 Bionic (Termux) some executables have TLS alignment issues
# that cause the dynamic linker to abort them; deferring to ctest keeps the
# build clean and lets individual tests be skipped at run time.
add_test(NAME qbuem_shm_tests              COMMAND qbuem_shm_tests)
add_test(NAME qbuem_canary_scatter_tests   COMMAND qbuem_canary_scatter_tests)
add_test(NAME qbuem_tests                  COMMAND qbuem_tests)
add_test(NAME qbuem_ext_tests              COMMAND qbuem_ext_tests)
add_test(NAME qbuem_v14_tests              COMMAND qbuem_v14_tests)
add_test(NAME qbuem_crypto_tests           COMMAND qbuem_crypto_tests)
add_test(NAME qbuem_enhancement_tests      COMMAND qbuem_enhancement_tests)
add_test(NAME qbuem_pipeline_guide_tests   COMMAND qbuem_pipeline_guide_tests)
add_test(NAME qbuem_util_tests             COMMAND qbuem_util_tests)
add_test(NAME qbuem_infra_tests            COMMAND qbuem_infra_tests)
add_test(NAME qbuem_middleware_tests       COMMAND qbuem_middleware_tests)
add_test(NAME qbuem_pipeline_advanced_tests COMMAND qbuem_pipeline_advanced_tests)
add_test(NAME qbuem_pipeline_ipc_tests     COMMAND qbuem_pipeline_ipc_tests)

# ── GridBitset radius queries + TiledBitset tests ─────────────────────────────
add_executable(qbuem_grid_spatial_tests
    grid_spatial_test.cpp
    ${QBUEM_TLS_FIX}
)
target_link_libraries(qbuem_grid_spatial_tests
    PRIVATE
    qbuem-stack::qbuem
    qbuem_test_main
)
add_test(NAME qbuem_grid_spatial_tests COMMAND qbuem_grid_spatial_tests)


add_subdirectory(conformance)

# ── App: probes, metrics, logs, errors, signals, StackController ───────────────
add_executable(qbuem_app_tests app_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_app_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_app_tests COMMAND qbuem_app_tests)

add_executable(qbuem_all_strain_tests all_strain_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_all_strain_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_all_strain_tests COMMAND qbuem_all_strain_tests)

add_executable(qbuem_msg_spread_tests msg_spread_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_msg_spread_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_msg_spread_tests COMMAND qbuem_msg_spread_tests)

add_executable(qbuem_team_tests team_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_team_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_team_tests COMMAND qbuem_team_tests)

add_executable(qbuem_ordered_action_tests ordered_action_test.cpp ${QBUEM_TLS_FIX})
target_link_libraries(qbuem_ordered_action_tests PRIVATE qbuem-stack::qbuem qbuem_test_main)
add_test(NAME qbuem_ordered_action_tests COMMAND qbuem_ordered_action_tests)
