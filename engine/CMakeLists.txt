cmake_minimum_required(VERSION 3.24)
project(roudamix-engine C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(RMX_COMMAND_CONTRACT "${CMAKE_CURRENT_SOURCE_DIR}/../contracts/command_contract.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${RMX_COMMAND_CONTRACT}")
file(READ "${RMX_COMMAND_CONTRACT}" RMX_COMMAND_CONTRACT_JSON)
string(LENGTH "${RMX_COMMAND_CONTRACT_JSON}" RMX_COMMAND_CONTRACT_LENGTH)
set(RMX_COMMAND_CONTRACT_LITERALS "")
set(RMX_COMMAND_CONTRACT_OFFSET 0)
while(RMX_COMMAND_CONTRACT_OFFSET LESS RMX_COMMAND_CONTRACT_LENGTH)
    math(EXPR RMX_COMMAND_CONTRACT_REMAINING
         "${RMX_COMMAND_CONTRACT_LENGTH} - ${RMX_COMMAND_CONTRACT_OFFSET}")
    if(RMX_COMMAND_CONTRACT_REMAINING GREATER 8000)
        set(RMX_COMMAND_CONTRACT_CHUNK_LENGTH 8000)
    else()
        set(RMX_COMMAND_CONTRACT_CHUNK_LENGTH ${RMX_COMMAND_CONTRACT_REMAINING})
    endif()
    string(SUBSTRING "${RMX_COMMAND_CONTRACT_JSON}" ${RMX_COMMAND_CONTRACT_OFFSET}
           ${RMX_COMMAND_CONTRACT_CHUNK_LENGTH} RMX_COMMAND_CONTRACT_CHUNK)
    string(APPEND RMX_COMMAND_CONTRACT_LITERALS
           "R\"RMX_CONTRACT(${RMX_COMMAND_CONTRACT_CHUNK})RMX_CONTRACT\"\n")
    math(EXPR RMX_COMMAND_CONTRACT_OFFSET
         "${RMX_COMMAND_CONTRACT_OFFSET} + ${RMX_COMMAND_CONTRACT_CHUNK_LENGTH}")
endwhile()
configure_file(src/command_contract_embed.hpp.in
               "${CMAKE_CURRENT_BINARY_DIR}/generated/command_contract_embed.hpp" @ONLY)

# Portable 發佈不得要求目標電腦先安裝 Visual C++ Redistributable。
# Debug 仍使用 debug CRT；Release 與其他非 Debug 組態使用靜態 release CRT。
if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

add_library(ebur128 STATIC third_party/libebur128/ebur128.c)
target_include_directories(ebur128 PUBLIC third_party/libebur128)
target_compile_definitions(ebur128 PRIVATE _USE_MATH_DEFINES)
add_library(loudness STATIC src/loudness.cpp)
target_include_directories(loudness PUBLIC src)
target_include_directories(loudness SYSTEM PUBLIC third_party)
target_link_libraries(loudness PUBLIC ebur128)
if(MSVC)
    target_compile_options(loudness PRIVATE /W4 /utf-8)
endif()

set(ASIO_SDK_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/asio-sdk)

# Steinberg ASIO SDK(只編 host 端 asiolist.cpp;/W0 壓 SDK 警告)
add_library(asio_sdk STATIC ${ASIO_SDK_DIR}/host/pc/asiolist.cpp)
target_include_directories(asio_sdk SYSTEM PUBLIC
    ${ASIO_SDK_DIR} ${ASIO_SDK_DIR}/common ${ASIO_SDK_DIR}/host ${ASIO_SDK_DIR}/host/pc)
target_link_libraries(asio_sdk PRIVATE ole32)
if(MSVC)
    target_compile_options(asio_sdk PRIVATE /W0)
endif()

# Steinberg VST3 SDK(hosting 子集,自 ProMixArea 縮編;/W0 壓 SDK 警告)
set(VST3_SDK_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/vst3-sdk)
add_library(vst3_sdk STATIC
    ${VST3_SDK_DIR}/base/source/baseiids.cpp
    ${VST3_SDK_DIR}/pluginterfaces/base/funknown.cpp
    ${VST3_SDK_DIR}/pluginterfaces/base/coreiids.cpp
    ${VST3_SDK_DIR}/pluginterfaces/base/conststringtable.cpp
    ${VST3_SDK_DIR}/pluginterfaces/base/ustring.cpp
    ${VST3_SDK_DIR}/public.sdk/source/common/commoniids.cpp
    ${VST3_SDK_DIR}/public.sdk/source/common/commonstringconvert.cpp
    ${VST3_SDK_DIR}/public.sdk/source/common/memorystream.cpp
    ${VST3_SDK_DIR}/public.sdk/source/common/threadchecker_win32.cpp
    ${VST3_SDK_DIR}/public.sdk/source/vst/vstinitiids.cpp
    ${VST3_SDK_DIR}/public.sdk/source/vst/hosting/connectionproxy.cpp
    ${VST3_SDK_DIR}/public.sdk/source/vst/hosting/hostclasses.cpp
    ${VST3_SDK_DIR}/public.sdk/source/vst/hosting/module.cpp
    ${VST3_SDK_DIR}/public.sdk/source/vst/hosting/module_win32.cpp
    ${VST3_SDK_DIR}/public.sdk/source/vst/hosting/parameterchanges.cpp
    ${VST3_SDK_DIR}/public.sdk/source/vst/hosting/pluginterfacesupport.cpp
    ${VST3_SDK_DIR}/public.sdk/source/vst/hosting/plugprovider.cpp
    ${VST3_SDK_DIR}/public.sdk/source/vst/hosting/processdata.cpp
    ${VST3_SDK_DIR}/public.sdk/source/vst/moduleinfo/moduleinfoparser.cpp
    ${VST3_SDK_DIR}/public.sdk/source/vst/utility/stringconvert.cpp
)
target_include_directories(vst3_sdk SYSTEM PUBLIC ${VST3_SDK_DIR})
if(MSVC)
    target_compile_options(vst3_sdk PRIVATE /W0 /Zc:char8_t-)
endif()

add_executable(roudamix-engine
    main.cpp
    src/command_contract.cpp
    src/protocol.cpp
    src/frame_io.cpp
    src/pcm_convert.cpp
    src/asio_device.cpp
    src/telemetry.cpp
    src/pdc_planner.cpp
    src/route_planner.cpp
    src/pdc_delay_line.cpp
    src/rt_crossfade.cpp
    src/track_graph.cpp
    src/audio_engine.cpp
    src/app_capture.cpp
    src/render_sink.cpp
    src/mic_capture.cpp
    src/wasapi_clock.cpp
    src/vst3_host.cpp
    src/editor_host.cpp
    src/session.cpp
    src/session_projection.cpp
    src/router.cpp
    src/sandbox.cpp
    src/vst_registry.cpp
)
target_include_directories(roudamix-engine PRIVATE src "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_include_directories(roudamix-engine SYSTEM PRIVATE third_party)
target_link_libraries(roudamix-engine PRIVATE loudness asio_sdk vst3_sdk user32 ole32 gdi32 gdiplus dwmapi mmdevapi psapi)
if(MSVC)
    target_compile_options(roudamix-engine PRIVATE /W4 /utf-8)
    # 診斷用:SEH address 反查(roudamix-engine.map)
    target_compile_options(roudamix-engine PRIVATE /Zi)
    target_link_options(roudamix-engine PRIVATE /MAP /DEBUG)
endif()

# 隔離試爆 worker:module 掃描/載入在獨立 process 試爆,壞 DLL 污染不了 engine
add_executable(roudamix-worker
    worker_main.cpp
    src/vst3_host.cpp
    src/vst_registry.cpp
)
target_include_directories(roudamix-worker PRIVATE src)
target_include_directories(roudamix-worker SYSTEM PRIVATE third_party)
target_link_libraries(roudamix-worker PRIVATE vst3_sdk user32 ole32)
if(MSVC)
    target_compile_options(roudamix-worker PRIVATE /W4 /utf-8)
endif()

enable_testing()

# 協議 conformance(純 fixture,不依賴 ASIO/Windows SDK)
add_executable(conformance_test tests/conformance_test.cpp src/protocol.cpp src/command_contract.cpp)
target_include_directories(conformance_test PRIVATE src "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_include_directories(conformance_test SYSTEM PRIVATE third_party)
if(MSVC)
    target_compile_options(conformance_test PRIVATE /W4 /utf-8)
endif()
add_test(NAME protocol_conformance
    COMMAND conformance_test "${CMAKE_CURRENT_SOURCE_DIR}/../fixtures/protocol")

add_executable(protocol_probe tests/protocol_probe.cpp src/protocol.cpp src/command_contract.cpp)
target_include_directories(protocol_probe PRIVATE src "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_include_directories(protocol_probe SYSTEM PRIVATE third_party)
if(MSVC)
    target_compile_options(protocol_probe PRIVATE /W4 /utf-8)
endif()
add_test(NAME protocol_parity
    COMMAND node "${CMAKE_CURRENT_SOURCE_DIR}/../scripts/protocol-parity.mjs")

# 轉換表 round-trip + meter accumulate 離線測試
add_executable(asio_device_test tests/asio_device_test.cpp src/asio_device.cpp src/pcm_convert.cpp)
target_include_directories(asio_device_test PRIVATE src)
target_include_directories(asio_device_test SYSTEM PRIVATE third_party)
target_link_libraries(asio_device_test PRIVATE asio_sdk ole32 user32)
if(MSVC)
    # /utf-8:原始碼含中文註解;缺了會被 CP950 誤讀吞換行(行號飄移+假語法錯)
    target_compile_options(asio_device_test PRIVATE /W4 /utf-8)
endif()
add_test(NAME asio_device COMMAND asio_device_test)

add_executable(audio_test tests/audio_test.cpp src/pcm_convert.cpp)
target_include_directories(audio_test PRIVATE src)
if(MSVC)
    target_compile_options(audio_test PRIVATE /W4 /utf-8)
endif()
add_test(NAME audio_convert_roundtrip COMMAND audio_test)

# VST3 host 縮編:scan 壞路徑必敗;本機有 plugin 才 load+process(否則 SKIP)
add_executable(vst3_host_test tests/vst3_host_test.cpp src/vst3_host.cpp)
target_include_directories(vst3_host_test PRIVATE src)
target_link_libraries(vst3_host_test PRIVATE vst3_sdk user32)
if(MSVC)
    target_compile_options(vst3_host_test PRIVATE /W4 /utf-8)
endif()
add_test(NAME vst3_host COMMAND vst3_host_test)

# session 檔案序列化/載入(無 plugin 環境;真 plugin roundtrip 走 legacy/m5a-engine-tracks.ps1)
add_executable(session_test tests/session_test.cpp src/session.cpp src/audio_engine.cpp
    src/pdc_planner.cpp src/route_planner.cpp src/pdc_delay_line.cpp src/rt_crossfade.cpp src/track_graph.cpp src/app_capture.cpp src/render_sink.cpp src/mic_capture.cpp src/wasapi_clock.cpp
    src/asio_device.cpp src/pcm_convert.cpp src/telemetry.cpp src/vst3_host.cpp
    src/sandbox.cpp src/vst_registry.cpp)
target_include_directories(session_test PRIVATE src)
target_include_directories(session_test SYSTEM PRIVATE third_party)
target_link_libraries(session_test PRIVATE loudness asio_sdk vst3_sdk user32 ole32 mmdevapi psapi)
if(MSVC)
    target_compile_options(session_test PRIVATE /W4 /utf-8)
endif()
add_test(NAME session COMMAND session_test)

# Router 公開 seam：protocol command 輸入、event/reply frames 輸出。
add_executable(router_test tests/router_test.cpp src/router.cpp src/session_projection.cpp
    src/session.cpp src/audio_engine.cpp src/protocol.cpp src/command_contract.cpp
    src/pdc_planner.cpp src/route_planner.cpp src/pdc_delay_line.cpp src/rt_crossfade.cpp
    src/track_graph.cpp src/app_capture.cpp src/render_sink.cpp src/mic_capture.cpp
    src/wasapi_clock.cpp
    src/asio_device.cpp src/pcm_convert.cpp src/telemetry.cpp src/vst3_host.cpp
    src/editor_host.cpp
    src/sandbox.cpp src/vst_registry.cpp)
target_include_directories(router_test PRIVATE src "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_include_directories(router_test SYSTEM PRIVATE third_party)
target_link_libraries(router_test PRIVATE loudness asio_sdk vst3_sdk user32 ole32 gdi32 gdiplus
    dwmapi mmdevapi psapi)
if(MSVC)
    target_compile_options(router_test PRIVATE /W4 /utf-8)
endif()
add_test(NAME router COMMAND router_test "${CMAKE_CURRENT_SOURCE_DIR}/../fixtures/router")

# track graph 純邏輯(system role 補齊/去重、ASIO channel 聯集;無音訊裝置)
add_executable(track_graph_test tests/track_graph_test.cpp src/track_graph.cpp)
target_include_directories(track_graph_test PRIVATE src)
target_include_directories(track_graph_test SYSTEM PRIVATE third_party)
if(MSVC)
    target_compile_options(track_graph_test PRIVATE /W4 /utf-8)
endif()
add_test(NAME track_graph COMMAND track_graph_test)

# 退休圖回收門閂(#15):reader 未退不可 delete;純邏輯,無裝置/VST。
add_executable(graph_retire_test tests/graph_retire_test.cpp)
target_include_directories(graph_retire_test PRIVATE src)
target_include_directories(graph_retire_test SYSTEM PRIVATE third_party)
if(MSVC)
    target_compile_options(graph_retire_test PRIVATE /W4 /utf-8)
endif()
add_test(NAME graph_retire COMMAND graph_retire_test)

# Plugin Delay Compensation planner:純 DAG/資源規劃，不依賴 audio device/VST。
add_executable(pdc_planner_test tests/pdc_planner_test.cpp src/pdc_planner.cpp)
target_include_directories(pdc_planner_test PRIVATE src)
if(MSVC)
    target_compile_options(pdc_planner_test PRIVATE /W4 /utf-8)
endif()
add_test(NAME pdc_planner COMMAND pdc_planner_test)

# RoutePlan:slot/bus/shadow/dry-delay 決策；純 value，不依賴 audio device/VST。
add_executable(route_planner_test tests/route_planner_test.cpp
    src/route_planner.cpp src/pdc_planner.cpp)
target_include_directories(route_planner_test PRIVATE src)
if(MSVC)
    target_compile_options(route_planner_test PRIVATE /W4 /utf-8)
endif()
add_test(NAME route_planner COMMAND route_planner_test)

add_executable(pdc_delay_line_test tests/pdc_delay_line_test.cpp src/pdc_delay_line.cpp)
target_include_directories(pdc_delay_line_test PRIVATE src)
if(MSVC)
    target_compile_options(pdc_delay_line_test PRIVATE /W4 /utf-8)
endif()
add_test(NAME pdc_delay_line COMMAND pdc_delay_line_test)

add_executable(system_volume_test tests/system_volume_test.cpp)
target_include_directories(system_volume_test PRIVATE src)
if(MSVC)
    target_compile_options(system_volume_test PRIVATE /W4 /utf-8)
endif()
add_test(NAME system_volume COMMAND system_volume_test)

add_executable(rt_crossfade_test tests/rt_crossfade_test.cpp src/rt_crossfade.cpp)
target_include_directories(rt_crossfade_test PRIVATE src)
if(MSVC)
    target_compile_options(rt_crossfade_test PRIVATE /W4 /utf-8)
endif()
add_test(NAME rt_crossfade COMMAND rt_crossfade_test)

# DriftReader 漂移校正讀頭:純值物件 + 腳本化 fifo 事件(無裝置/執行緒/時鐘;
# spec #10 —— header-only,只需 include path)
add_executable(drift_reader_test tests/drift_reader_test.cpp)
target_include_directories(drift_reader_test PRIVATE src)
if(MSVC)
    target_compile_options(drift_reader_test PRIVATE /W4 /utf-8)
endif()
add_test(NAME drift_reader COMMAND drift_reader_test)

# pipe transport 認證 prelude(issue #16):真 pipe pair + 純函數
add_executable(frame_io_test tests/frame_io_test.cpp src/frame_io.cpp)
target_include_directories(frame_io_test PRIVATE src)
target_include_directories(frame_io_test SYSTEM PRIVATE third_party)
if(MSVC)
    target_compile_options(frame_io_test PRIVATE /W4 /utf-8)
endif()
add_test(NAME frame_io COMMAND frame_io_test)

add_executable(pdc_audio_path_test tests/pdc_audio_path_test.cpp
    src/route_planner.cpp src/pdc_planner.cpp src/pdc_delay_line.cpp)
target_include_directories(pdc_audio_path_test PRIVATE src)
if(MSVC)
    target_compile_options(pdc_audio_path_test PRIVATE /W4 /utf-8)
endif()
add_test(NAME pdc_audio_path COMMAND pdc_audio_path_test)

add_executable(telemetry_test tests/telemetry_test.cpp src/telemetry.cpp)
target_include_directories(telemetry_test PRIVATE src)
if(MSVC)
    target_compile_options(telemetry_test PRIVATE /W4 /utf-8)
endif()
add_test(NAME telemetry COMMAND telemetry_test)

# Active graph snapshot table 與 SHM metadata 的跨通道契約。
add_executable(telemetry_strip_contract_test tests/telemetry_strip_contract_test.cpp
    src/session_projection.cpp src/protocol.cpp src/command_contract.cpp src/audio_engine.cpp
    src/pdc_planner.cpp src/route_planner.cpp src/pdc_delay_line.cpp src/rt_crossfade.cpp
    src/track_graph.cpp src/app_capture.cpp src/render_sink.cpp src/mic_capture.cpp
    src/wasapi_clock.cpp
    src/asio_device.cpp src/pcm_convert.cpp src/telemetry.cpp src/vst3_host.cpp src/sandbox.cpp)
target_include_directories(telemetry_strip_contract_test PRIVATE src
    "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_include_directories(telemetry_strip_contract_test SYSTEM PRIVATE third_party)
target_link_libraries(telemetry_strip_contract_test PRIVATE loudness asio_sdk vst3_sdk user32 ole32
    mmdevapi psapi)
if(MSVC)
    target_compile_options(telemetry_strip_contract_test PRIVATE /W4 /utf-8)
endif()
add_test(NAME telemetry_strip_contract COMMAND telemetry_strip_contract_test)

# Deterministic test-only VST3：可切 latency、送 kLatencyChanged、耗 CPU、process fail。
add_library(rmx_latency_fixture MODULE
    tests/latency_fixture_vst3.cpp
    ${VST3_SDK_DIR}/base/source/fdebug.cpp
    ${VST3_SDK_DIR}/base/source/fobject.cpp
    ${VST3_SDK_DIR}/base/source/fstring.cpp
    ${VST3_SDK_DIR}/base/source/updatehandler.cpp
    ${VST3_SDK_DIR}/base/thread/source/flock.cpp
    ${VST3_SDK_DIR}/public.sdk/source/common/pluginview.cpp
    ${VST3_SDK_DIR}/public.sdk/source/main/dllmain.cpp
    ${VST3_SDK_DIR}/public.sdk/source/main/pluginfactory.cpp
    ${VST3_SDK_DIR}/public.sdk/source/vst/vstaudioeffect.cpp
    ${VST3_SDK_DIR}/public.sdk/source/vst/vstbus.cpp
    ${VST3_SDK_DIR}/public.sdk/source/vst/vstcomponent.cpp
    ${VST3_SDK_DIR}/public.sdk/source/vst/vstcomponentbase.cpp
    ${VST3_SDK_DIR}/public.sdk/source/vst/vsteditcontroller.cpp
    ${VST3_SDK_DIR}/public.sdk/source/vst/vstparameters.cpp)
target_include_directories(rmx_latency_fixture SYSTEM PRIVATE ${VST3_SDK_DIR})
target_link_libraries(rmx_latency_fixture PRIVATE vst3_sdk user32 gdi32)
set_target_properties(rmx_latency_fixture PROPERTIES PREFIX "" SUFFIX ".vst3")
if(MSVC)
    target_compile_options(rmx_latency_fixture PRIVATE /W0 /utf-8 /Zc:char8_t-)
endif()

add_executable(latency_fixture_test tests/latency_fixture_test.cpp src/vst3_host.cpp)
target_include_directories(latency_fixture_test PRIVATE src)
target_link_libraries(latency_fixture_test PRIVATE vst3_sdk user32)
add_dependencies(latency_fixture_test rmx_latency_fixture)
if(MSVC)
    target_compile_options(latency_fixture_test PRIVATE /W4 /utf-8)
endif()
add_test(NAME latency_fixture COMMAND latency_fixture_test $<TARGET_FILE:rmx_latency_fixture>)

# 完整的 Router + 引擎複製測試，使用確定性 VST 與正式 worker preflight。
get_target_property(RMX_COPY_TEST_SOURCES router_test SOURCES)
list(REMOVE_ITEM RMX_COPY_TEST_SOURCES tests/router_test.cpp)
add_executable(plugin_copy_test tests/plugin_copy_test.cpp ${RMX_COPY_TEST_SOURCES})
target_include_directories(plugin_copy_test PRIVATE src "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_include_directories(plugin_copy_test SYSTEM PRIVATE third_party)
target_link_libraries(plugin_copy_test PRIVATE loudness asio_sdk vst3_sdk user32 ole32 gdi32 gdiplus dwmapi mmdevapi psapi)
add_dependencies(plugin_copy_test rmx_latency_fixture roudamix-worker)
if(MSVC)
    target_compile_options(plugin_copy_test PRIVATE /W4 /utf-8)
endif()
add_test(NAME plugin_copy COMMAND plugin_copy_test $<TARGET_FILE:rmx_latency_fixture>)

# 原生 editor chrome 縮放：固定/可調整/回報尺寸不符的測試 view，不使用音訊裝置。
add_executable(editor_host_scale_test tests/editor_host_scale_test.cpp ${RMX_COPY_TEST_SOURCES})
target_include_directories(editor_host_scale_test PRIVATE src "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_include_directories(editor_host_scale_test SYSTEM PRIVATE third_party)
target_link_libraries(editor_host_scale_test PRIVATE loudness asio_sdk vst3_sdk user32 ole32 gdi32 gdiplus dwmapi mmdevapi psapi)
add_dependencies(editor_host_scale_test rmx_latency_fixture roudamix-worker)
if(MSVC)
    target_compile_options(editor_host_scale_test PRIVATE /W4 /utf-8)
endif()
add_test(NAME editor_host_scale COMMAND editor_host_scale_test $<TARGET_FILE:rmx_latency_fixture>)

# Real engine/Router/pumps, deterministic Windows audio endpoints, no physical devices.
add_executable(wasapi_runtime_test tests/wasapi_runtime_test.cpp tests/fake_wasapi.cpp ${RMX_COPY_TEST_SOURCES})
target_include_directories(wasapi_runtime_test PRIVATE src tests "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_include_directories(wasapi_runtime_test SYSTEM PRIVATE third_party)
target_link_libraries(wasapi_runtime_test PRIVATE loudness asio_sdk vst3_sdk user32 ole32 gdi32 gdiplus dwmapi mmdevapi psapi)
target_compile_options(wasapi_runtime_test PRIVATE /W4 /utf-8 /FI"${CMAKE_CURRENT_SOURCE_DIR}/tests/fake_wasapi.hpp")
add_dependencies(wasapi_runtime_test rmx_latency_fixture roudamix-worker)
add_test(NAME wasapi_runtime COMMAND wasapi_runtime_test $<TARGET_FILE:rmx_latency_fixture>)

add_test(NAME worker_error_ui COMMAND powershell -NoProfile -ExecutionPolicy Bypass
    -File "${CMAKE_CURRENT_SOURCE_DIR}/../scripts/worker-error-ui.test.ps1"
    -WorkerPath $<TARGET_FILE:roudamix-worker>)

# VST registry 純檔案邏輯：fingerprint、增量命中、去重、原子持久化。
add_executable(vst_registry_test tests/vst_registry_test.cpp src/vst_registry.cpp)
target_include_directories(vst_registry_test PRIVATE src)
target_include_directories(vst_registry_test SYSTEM PRIVATE third_party)
if(MSVC)
    target_compile_options(vst_registry_test PRIVATE /W4 /utf-8)
endif()
add_test(NAME vst_registry COMMAND vst_registry_test)

add_executable(loudness_test tests/loudness_test.cpp)
target_link_libraries(loudness_test PRIVATE loudness)
add_test(NAME loudness COMMAND loudness_test)

add_executable(loudness_engine_test tests/loudness_engine_test.cpp tests/fake_wasapi.cpp ${RMX_COPY_TEST_SOURCES})
target_include_directories(loudness_engine_test PRIVATE src tests "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_include_directories(loudness_engine_test SYSTEM PRIVATE third_party)
target_link_libraries(loudness_engine_test PRIVATE loudness asio_sdk vst3_sdk user32 ole32 gdi32 gdiplus dwmapi mmdevapi psapi)
target_compile_options(loudness_engine_test PRIVATE /W4 /utf-8 /FI"${CMAKE_CURRENT_SOURCE_DIR}/tests/fake_wasapi.hpp")
add_dependencies(loudness_engine_test rmx_latency_fixture roudamix-worker)
add_test(NAME loudness_engine COMMAND loudness_engine_test $<TARGET_FILE:rmx_latency_fixture>)
