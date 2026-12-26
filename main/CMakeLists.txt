# Phase 35 — per-form firmware. LAMPOS_FORM comes from the environment
# (build.sh exports it before idf.py); see top-level CMakeLists.txt for why.
if(DEFINED ENV{LAMPOS_FORM} AND NOT "$ENV{LAMPOS_FORM}" STREQUAL "")
    set(LAMPOS_FORM "$ENV{LAMPOS_FORM}")
endif()
if(NOT DEFINED LAMPOS_FORM OR LAMPOS_FORM STREQUAL "")
    message(FATAL_ERROR
        "LAMPOS_FORM is not set. Export it (build.sh does this automatically) "
        "or invoke idf.py via scripts/build.sh --form <name>.")
endif()
message(STATUS "Building lampos firmware for form: ${LAMPOS_FORM}")

# Run the generator before compilation so the registry + per-effect param
# helpers exist in build/generated/ when the compiler reaches them.
set(LAMPOS_HC_ROOT    "${CMAKE_CURRENT_SOURCE_DIR}/../hardcoded")
set(LAMPOS_HC_FORM    "${LAMPOS_HC_ROOT}/${LAMPOS_FORM}")
set(LAMPOS_HC_ALL     "${LAMPOS_HC_ROOT}/all")
set(LAMPOS_GEN_DIR    "${CMAKE_BINARY_DIR}/generated")
set(LAMPOS_GEN_PY     "${CMAKE_CURRENT_SOURCE_DIR}/../scripts/gen_hardcoded.py")

file(MAKE_DIRECTORY "${LAMPOS_GEN_DIR}")

# Scan for the form's effect sources so cmake re-runs the generator if any
# of them change. file(GLOB ...) is normally CMake-poison for SRCS lists but
# here it's only used as a dependency hint to trigger the generator — the
# actual compiled source list comes from the generator's output.
set(LAMPOS_HC_FORM_SRCS "")
if(IS_DIRECTORY "${LAMPOS_HC_FORM}")
    file(GLOB LAMPOS_HC_FORM_SRCS "${LAMPOS_HC_FORM}/*.c")
endif()

set(LAMPOS_HC_ALL_SRCS "")
if(IS_DIRECTORY "${LAMPOS_HC_ALL}")
    file(GLOB LAMPOS_HC_ALL_SRCS "${LAMPOS_HC_ALL}/*.c")
endif()

execute_process(
    COMMAND ${CMAKE_COMMAND} -E echo "Generating hardcoded effect registry for form '${LAMPOS_FORM}'..."
)
execute_process(
    COMMAND python3 "${LAMPOS_GEN_PY}"
            --form "${LAMPOS_FORM}"
            --src-dir "${LAMPOS_HC_ROOT}"
            --out-dir "${LAMPOS_GEN_DIR}"
    RESULT_VARIABLE LAMPOS_GEN_RC
    OUTPUT_VARIABLE LAMPOS_GEN_OUT
    ERROR_VARIABLE  LAMPOS_GEN_ERR
)
if(NOT LAMPOS_GEN_RC EQUAL 0)
    message(FATAL_ERROR "gen_hardcoded.py failed (${LAMPOS_GEN_RC}):\n${LAMPOS_GEN_ERR}")
endif()
if(LAMPOS_GEN_OUT OR LAMPOS_GEN_ERR)
    message(STATUS "gen_hardcoded.py: ${LAMPOS_GEN_OUT}${LAMPOS_GEN_ERR}")
endif()

# Re-run the generator if it or any handwritten effect source changes — without
# this, editing fire.c wouldn't refresh the params header / registry.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${LAMPOS_GEN_PY}")
foreach(src IN LISTS LAMPOS_HC_FORM_SRCS LAMPOS_HC_ALL_SRCS)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${src}")
endforeach()

# Pick up the generated registry + per-effect param .c files.
file(GLOB LAMPOS_GEN_SRCS "${LAMPOS_GEN_DIR}/*.c")

# Agent-facing API contract. docs/openapi.json is the source of truth (kept in
# git, mirrored to the public repo); gzip it at configure time and embed the
# result, served at GET /api/openapi.json. Deterministic (mtime 0) so the
# firmware image doesn't change when nothing did.
set(LAMPOS_OPENAPI_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../docs/openapi.json")
set(LAMPOS_OPENAPI_GZ  "${LAMPOS_GEN_DIR}/openapi.json.gz")
if(NOT EXISTS "${LAMPOS_OPENAPI_SRC}")
    message(FATAL_ERROR "missing ${LAMPOS_OPENAPI_SRC} (the OpenAPI contract served at /api/openapi.json)")
endif()
execute_process(
    COMMAND python3 -c
        "import gzip,sys; d=open(sys.argv[1],'rb').read(); open(sys.argv[2],'wb').write(gzip.compress(d, 9, mtime=0))"
        "${LAMPOS_OPENAPI_SRC}" "${LAMPOS_OPENAPI_GZ}"
    RESULT_VARIABLE LAMPOS_GZ_RC
    ERROR_VARIABLE  LAMPOS_GZ_ERR
)
if(NOT LAMPOS_GZ_RC EQUAL 0)
    message(FATAL_ERROR "gzip of docs/openapi.json failed (${LAMPOS_GZ_RC}):\n${LAMPOS_GZ_ERR}")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${LAMPOS_OPENAPI_SRC}")

# The portal pages are embedded gzip-packed and served that way (send_page()
# in http_server.c): plain they took 190 KB of the image, packed about 60 KB.
# scripts/gen-portal-gz.py describes the format.
set(LAMPOS_PORTAL_FILES
    style.css index.html control.html network.html test.html compose.html
    draw.html ota.html mqtt.html ntp.html js.html api.html shade-runtime.js)
set(LAMPOS_PORTAL_GZ "")
foreach(f ${LAMPOS_PORTAL_FILES})
    set(src "${CMAKE_CURRENT_SOURCE_DIR}/../portal/${f}")
    execute_process(
        COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/../scripts/gen-portal-gz.py" "${src}" "${LAMPOS_GEN_DIR}/${f}.gz"
        RESULT_VARIABLE LAMPOS_GZ_RC
        ERROR_VARIABLE  LAMPOS_GZ_ERR
    )
    if(NOT LAMPOS_GZ_RC EQUAL 0)
        message(FATAL_ERROR "packing portal/${f} failed (${LAMPOS_GZ_RC}):\n${LAMPOS_GZ_ERR}")
    endif()
    list(APPEND LAMPOS_PORTAL_GZ "${LAMPOS_GEN_DIR}/${f}.gz")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${src}")
endforeach()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/../scripts/gen-portal-gz.py")

# Custom forms exist only on the strip build: the parser, the wiring table and
# the storage are not linked elsewhere; lamp_form_none.c answers lamp_form.h.
if(LAMPOS_FORM STREQUAL "strip")
    set(LAMPOS_FORM_SRCS "form_text.c" "form_map.c" "lamp_form.c")
    set(LAMPOS_FORM_TXT "../portal/segments.js")   # the wiring-check effect, strip build only
else()
    set(LAMPOS_FORM_SRCS "lamp_form_none.c")
    set(LAMPOS_FORM_TXT "")
endif()

idf_component_register(
    SRCS
        "main.c"
        "config_store.c"
        "wifi.c"
        "captive_portal.c"
        "captive_dns.c"
        "http_server.c"
        "http_slowest.c"
        "ws_server.c"
        "led_control.c"
        "light_api.c"
        "frame_store.c"
        "image_store.c"
        "image_api.c"
        "error_light.c"
        "ota_update.c"
        "plaiiin_mqtt.c"
        "time_sync.c"
        "js_storage.c"
        "js_file_name.c"
        "js_player.c"
        "js_api.c"
        "mdns_service.c"
        "bt_service.c"
        "device_id.c"
        "buttons.c"
        "scene_order.c"
        "factory_reset.c"
        "ai_key_api.c"
        "reset_key_api.c"
        "plug_reset.c"
        "boot_guard.c"
        "scene_store.c"
        "scene_file_name.c"
        "scene_api.c"
        "form_api.c"
        "scene_run.c"
        "scene_run_boot.c"
        "scene_run_apply.c"
        "timeline_json.c"
        "pairing.c"
        "form_prompt.c"
        ${LAMPOS_FORM_SRCS}
        "keys.c"
        "ai_access.c"
        "wormhole.c"
        "hardcoded_runtime.c"
        "swarm_radio.c"
        "swarm.c"
        "swarm_order.c"
        "swarm_ver.c"
        ${LAMPOS_HC_ALL_SRCS}
        ${LAMPOS_HC_FORM_SRCS}
        ${LAMPOS_GEN_SRCS}
    INCLUDE_DIRS
        "."
        "${LAMPOS_GEN_DIR}"
    REQUIRES
        esp_http_server
        json
        mbedtls
        esp_wifi
        esp_event
        esp_netif
        nvs_flash
        esp_driver_spi
        driver
        esp_driver_gpio
        esp_system
        esp_partition
        app_update
        spiffs
        mqtt
        plbc
        bt
        button
    EMBED_FILES
        "${LAMPOS_OPENAPI_GZ}"
        ${LAMPOS_PORTAL_GZ}
    EMBED_TXTFILES
        "../portal/noop.js"
        ${LAMPOS_FORM_TXT}
)

# Bake the form name into the firmware as a compile-time constant so the OTA
# check in light_api.c can verify the incoming binary matches the device.
target_compile_definitions(${COMPONENT_LIB} PRIVATE LAMPOS_FORM_STR=\"${LAMPOS_FORM}\")
if(LAMPOS_FORM STREQUAL "strip")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE LAMPOS_FORM_STRIP)
endif()
