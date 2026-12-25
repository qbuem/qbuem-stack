# Examples

Complete programs, one per source file, except for vision. CI builds and runs all of them, also with
sanitizers, and sends requests to the servers (`tool/run_examples.py`). What a program shows and how to run it is
written at its top.

```bash
cmake -B build && cmake --build build --target hello_world
build/examples/hello_world
```

**Begin with** [hello_world](01-foundation/hello_world/hello_world.cpp),
[async_timer](01-foundation/async_timer/async_timer.cpp),
[tcp_echo_server](02-network/tcp_echo_server/tcp_echo_server.cpp),
[pipeline_fanout](05-pipeline/fanout/pipeline_fanout.cpp).

| | |
| :-- | :-- |
| **Tasks, time, settings** | [offload_pool](01-foundation/offload_pool/offload_pool_example.cpp): blocking work · [tick_loop](01-foundation/tick_loop/tick_loop_example.cpp): fixed time steps · [micro_ticker](01-foundation/micro_ticker/micro_ticker_example.cpp): intervals below a millisecond · [timer_wheel](08-observability/timer_wheel/timer_wheel_example.cpp) · [task_group](08-observability/task_group/task_group_example.cpp): several tasks at once · [config](01-foundation/config/config_example.cpp) |
| **HTTP** | [http2_server](02-network/http2_server/http2_server_example.cpp) · [grpc](02-network/grpc/grpc_example.cpp) · [http_fetch](02-network/http_fetch/http_fetch_example.cpp): the client · [ws_game_server](02-network/ws_game_server/ws_game_server.cpp): WebSocket rooms · [websocket](02-network/websocket/websocket_example.cpp): only the frames · [middleware](11-advanced-apps/middleware/middleware_example.cpp)¹ · [security_middleware](04-codec-security/security_middleware/security_middleware_example.cpp) · [coro_json](09-database/coro_json/coro_json.cpp)¹ |
| **Access, several customers** | [rs256_auth](12-saas/rs256_auth/rs256_auth_example.cpp): tokens of an identity provider · [quota](12-saas/quota/quota_example.cpp) · [crypto_primitives](04-codec-security/crypto_primitives/crypto_primitives_example.cpp) · [crypto_url](04-codec-security/crypto_url/crypto_url_example.cpp) |
| **Sockets, framing** | [udp_unix_socket](02-network/udp_unix_socket/udp_unix_socket_example.cpp) · [udp_advanced](02-network/udp_advanced/udp_advanced_example.cpp) · [codec](04-codec-security/codec/codec_example.cpp) · [transport_codec](04-codec-security/transport_codec/transport_codec_example.cpp) · [transport_plain](04-codec-security/transport_plain/transport_plain_example.cpp) · [scatter_send](06-ipc-messaging/scatter_send/scatter_send_example.cpp) · [kqueue](10-hardware/kqueue_sophistication/kqueue_sophistication.cpp) (macOS) |
| **Pipelines** | [async_sensors](05-pipeline/async_sensors/async_sensors_example.cpp): merge sources of different rates, `tee()` the result · [dynamic_hotswap](05-pipeline/dynamic_hotswap/pipeline_dynamic_hotswap.cpp) · [dynamic_router](05-pipeline/dynamic_router/dynamic_router_example.cpp) · [hardware_batching](05-pipeline/hardware_batching/pipeline_hardware_batching.cpp) · [windowed_action](05-pipeline/windowed_action/windowed_action_example.cpp) · [sensor_fusion](05-pipeline/sensor_fusion/pipeline_sensor_fusion.cpp) · [observer_health](05-pipeline/observer_health/pipeline_observer_health_example.cpp) · [backpressure_monitor](05-pipeline/backpressure_monitor/backpressure_monitor_example.cpp) |
| **When things fail** | [resilience](07-resilience/resilience/resilience_example.cpp): retry, circuit breaker, dead letters · [saga](07-resilience/saga/saga_example.cpp) · [checkpoint](07-resilience/checkpoint/checkpoint_example.cpp) · [idempotency_slo](07-resilience/idempotency_slo/idempotency_slo_example.cpp) · [canary](07-resilience/canary/canary_example.cpp) · [scatter_gather](07-resilience/scatter_gather/scatter_gather_example.cpp) |
| **Between threads and processes** | [shm_channel](06-ipc-messaging/shm_channel/shm_channel_example.cpp) · [shm_prices_and_log](06-ipc-messaging/shm_prices_and_log/shm_prices_and_log_example.cpp) · [shm_calls](06-ipc-messaging/shm_calls/shm_calls_example.cpp) · [ipc_pipeline](06-ipc-messaging/ipc_pipeline/ipc_pipeline_example.cpp) · [message_bus](06-ipc-messaging/message_bus/message_bus_example.cpp) · [priority_spsc_channel](06-ipc-messaging/priority_spsc_channel/priority_spsc_channel_example.cpp) |
| **Memory** | [arena](03-memory/arena/arena_example.cpp) · [zero_copy_arena_channel](03-memory/zero_copy_arena_channel/zero_copy_arena_channel_example.cpp) · [numa_hugepages](03-memory/numa_hugepages/numa_hugepages_example.cpp) · [lockfree_bench](03-memory/lockfree_bench/lockfree_bench.cpp): with and without the library · [smart_cache](09-database/smart_cache/smart_cache_example.cpp) |
| **Data, tracing** | [db_session](09-database/db_session/db_session_example.cpp)¹ · [entity](12-saas/entity/entity_example.cpp)¹ · [tracing](08-observability/tracing/tracing_example.cpp) · [otlp_export](12-saas/otlp_export/otlp_export_example.cpp) |
| **Larger ones** | [perception](11-advanced-apps/perception/perception_example.cpp): camera and motion sensors in one pipeline, a network on GPU, NPU or CPU with a time limit and a backup, and models that change while it runs · [fusion_station](11-advanced-apps/fusion_station/fusion_station_example.cpp): sensors in another process, a static pipeline that fuses them, a dynamic one that decides and is changed while it runs · [vision](11-advanced-apps/vision/vision_example.cpp): camera, neural network (CPU or Metal, whichever is faster) and display in three processes, with shared memory, pools, an arena and a graph · [trading_platform](11-advanced-apps/trading_platform/trading_platform.cpp)¹ · [game_server](11-advanced-apps/game_server/game_server.cpp)¹ · [hft_matching](11-advanced-apps/hft_matching/hft_matching.cpp) · [open_world](11-advanced-apps/open_world/open_world_example.cpp) · [spatial_fusion](11-advanced-apps/spatial_fusion/spatial_fusion_example.cpp) · [sensor_fusion](11-advanced-apps/sensor_fusion/sensor_fusion_example.cpp) · [autonomous_driving](11-advanced-apps/autonomous_driving/autonomous_driving_fusion.cpp) · [io_metrics_dashboard](11-advanced-apps/io_metrics_dashboard/io_metrics_dashboard.cpp) |

¹ uses [qbuem-json](https://github.com/qbuem/qbuem-json), which CMake fetches.

The larger ones are demonstrations with invented data: no exchange, no vehicle and no game runs on them.
