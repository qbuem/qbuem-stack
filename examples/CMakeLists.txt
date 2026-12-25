# One program per source file, named after it.
set(programs
    01-foundation/async_timer/async_timer.cpp
    01-foundation/config/config_example.cpp
    01-foundation/hello_world/hello_world.cpp
    01-foundation/micro_ticker/micro_ticker_example.cpp
    01-foundation/offload_pool/offload_pool_example.cpp
    01-foundation/tick_loop/tick_loop_example.cpp
    02-network/grpc/grpc_example.cpp
    02-network/http2_server/http2_server_example.cpp
    02-network/http_fetch/http_fetch_example.cpp
    02-network/tcp_echo_server/tcp_echo_server.cpp
    02-network/udp_advanced/udp_advanced_example.cpp
    02-network/udp_unix_socket/udp_unix_socket_example.cpp
    02-network/websocket/websocket_example.cpp
    02-network/ws_game_server/ws_game_server.cpp
    03-memory/arena/arena_example.cpp
    03-memory/lockfree_bench/lockfree_bench.cpp
    03-memory/numa_hugepages/numa_hugepages_example.cpp
    03-memory/zero_copy_arena_channel/zero_copy_arena_channel_example.cpp
    04-codec-security/codec/codec_example.cpp
    04-codec-security/crypto_primitives/crypto_primitives_example.cpp
    04-codec-security/crypto_url/crypto_url_example.cpp
    04-codec-security/security_middleware/security_middleware_example.cpp
    04-codec-security/transport_codec/transport_codec_example.cpp
    04-codec-security/transport_plain/transport_plain_example.cpp
    05-pipeline/async_sensors/async_sensors_example.cpp
    05-pipeline/backpressure_monitor/backpressure_monitor_example.cpp
    05-pipeline/dynamic_hotswap/pipeline_dynamic_hotswap.cpp
    05-pipeline/dynamic_router/dynamic_router_example.cpp
    05-pipeline/fanout/pipeline_fanout.cpp
    05-pipeline/hardware_batching/pipeline_hardware_batching.cpp
    05-pipeline/observer_health/pipeline_observer_health_example.cpp
    05-pipeline/sensor_fusion/pipeline_sensor_fusion.cpp
    05-pipeline/windowed_action/windowed_action_example.cpp
    06-ipc-messaging/ipc_pipeline/ipc_pipeline_example.cpp
    06-ipc-messaging/message_bus/message_bus_example.cpp
    06-ipc-messaging/priority_spsc_channel/priority_spsc_channel_example.cpp
    06-ipc-messaging/scatter_send/scatter_send_example.cpp
    06-ipc-messaging/shm_channel/shm_channel_example.cpp
    06-ipc-messaging/shm_calls/shm_calls_example.cpp
    06-ipc-messaging/shm_prices_and_log/shm_prices_and_log_example.cpp
    07-resilience/canary/canary_example.cpp
    07-resilience/checkpoint/checkpoint_example.cpp
    07-resilience/idempotency_slo/idempotency_slo_example.cpp
    07-resilience/resilience/resilience_example.cpp
    07-resilience/saga/saga_example.cpp
    07-resilience/scatter_gather/scatter_gather_example.cpp
    08-observability/task_group/task_group_example.cpp
    08-observability/timer_wheel/timer_wheel_example.cpp
    08-observability/tracing/tracing_example.cpp
    09-database/smart_cache/smart_cache_example.cpp
    11-advanced-apps/autonomous_driving/autonomous_driving_fusion.cpp
    11-advanced-apps/fusion_station/fusion_station_example.cpp
    11-advanced-apps/hft_matching/hft_matching.cpp
    11-advanced-apps/io_metrics_dashboard/io_metrics_dashboard.cpp
    11-advanced-apps/open_world/open_world_example.cpp
    11-advanced-apps/sensor_fusion/sensor_fusion_example.cpp
    11-advanced-apps/spatial_fusion/spatial_fusion_example.cpp
    12-saas/otlp_export/otlp_export_example.cpp
    12-saas/quota/quota_example.cpp
    12-saas/rs256_auth/rs256_auth_example.cpp
)
if(APPLE)
    list(APPEND programs 10-hardware/kqueue_sophistication/kqueue_sophistication.cpp)
endif()
foreach(source IN LISTS programs)
    get_filename_component(name ${source} NAME_WE)
    add_executable(${name} ${source})
    target_link_libraries(${name} PRIVATE qbuem-stack::qbuem)
endforeach()

# These use qbuem-json too.
foreach(source IN ITEMS
    09-database/coro_json/coro_json.cpp
    09-database/db_session/db_session_example.cpp
    11-advanced-apps/game_server/game_server.cpp
    11-advanced-apps/middleware/middleware_example.cpp
    11-advanced-apps/trading_platform/trading_platform.cpp
    12-saas/entity/entity_example.cpp
)
    get_filename_component(name ${source} NAME_WE)
    add_executable(${name} ${source})
    target_link_libraries(${name} PRIVATE qbuem-stack::qbuem qbuem_json::qbuem_json)
endforeach()

# With a neural network, on whatever there is.
foreach(source IN ITEMS
    11-advanced-apps/perception/perception_example.cpp
    11-advanced-apps/vision/vision_example.cpp
)
    get_filename_component(name ${source} NAME_WE)
    add_executable(${name} ${source})
    target_link_libraries(${name} PRIVATE qbuem-stack::qbuem qbuem-stack::accel)
endforeach()

add_executable(video_station_example 11-advanced-apps/video_station/video_station_example.cpp)
target_link_libraries(video_station_example PRIVATE qbuem-stack::video-web)

add_executable(watch_station_example 11-advanced-apps/watch_station/watch_station_example.cpp)
target_link_libraries(watch_station_example PRIVATE qbuem-stack::video-web qbuem-stack::accel)
add_executable(detector_example 11-advanced-apps/detector/detector_example.cpp)
target_link_libraries(detector_example PRIVATE qbuem-stack::video-detect)
if(QBUEM_ONNX)
    target_link_libraries(detector_example PRIVATE qbuem-stack::accel-onnx)
    target_compile_definitions(detector_example PRIVATE WITH_ONNX)
endif()
add_executable(media_server_example 11-advanced-apps/media_server/media_server_example.cpp)
target_link_libraries(media_server_example PRIVATE qbuem-stack::video-web)
if(QBUEM_FFMPEG)
    target_link_libraries(media_server_example PRIVATE qbuem-stack::video-ffmpeg)
    target_compile_definitions(media_server_example PRIVATE WITH_FFMPEG)
endif()
