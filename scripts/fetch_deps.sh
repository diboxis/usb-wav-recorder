#!/usr/bin/env bash
# Downloads the four third-party libraries into ./components at pinned versions.
# Done here instead of the ESP Component Registry so the build never depends on
# registry dependency resolution (which pulled an incompatible LVGL 9 manifest).
set -euo pipefail
cd "$(dirname "$0")/.."

LVGL_TAG="v8.4.0"                                          # github.com/lvgl/lvgl
BSP_SHA="850ee485e9b03c32bc2a2bbc433dbfe98c132a6d"         # github.com/espressif/esp-bsp (esp_lvgl_port, esp_lcd_touch)
USB_SHA="f037377fc27841425608156ae3b68fc3de52b198"         # github.com/espressif/esp-usb (usb_host_uac)

COMP="$PWD/components"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

sparse_fetch() {   # url sha dest-dir paths...
    local url="$1" sha="$2" dest="$3"; shift 3
    git clone -q --filter=blob:none --no-checkout "$url" "$dest"
    git -C "$dest" sparse-checkout set "$@"
    git -C "$dest" checkout -q "$sha"
}

if [ ! -d "$COMP/lvgl" ]; then
    echo ">> LVGL $LVGL_TAG"
    git clone -q --depth 1 --branch "$LVGL_TAG" https://github.com/lvgl/lvgl.git "$COMP/lvgl"
    rm -rf "$COMP/lvgl/.git" "$COMP/lvgl/docs" "$COMP/lvgl/tests" "$COMP/lvgl/idf_component.yml"
fi

if [ ! -d "$COMP/esp_lvgl_port" ] || [ ! -d "$COMP/esp_lcd_touch" ]; then
    echo ">> esp_lvgl_port + esp_lcd_touch @ ${BSP_SHA:0:7}"
    sparse_fetch https://github.com/espressif/esp-bsp.git "$BSP_SHA" "$TMP/bsp" \
        components/esp_lvgl_port components/lcd_touch/esp_lcd_touch
    rm -rf "$COMP/esp_lvgl_port" "$COMP/esp_lcd_touch"
    cp -r "$TMP/bsp/components/esp_lvgl_port" "$COMP/esp_lvgl_port"
    cp -r "$TMP/bsp/components/lcd_touch/esp_lcd_touch" "$COMP/esp_lcd_touch"
    rm -rf "$COMP/esp_lvgl_port/"{examples,test_apps,docs,idf_component.yml} "$COMP/esp_lcd_touch/idf_component.yml"
    # LVGL is a local component here, so its version cannot be read from the registry: tell the port it is 8.4
    sed -i 's|set(lvgl_ver \$ENV{LVGL_VERSION}).*|set(lvgl_ver 8.4.0)|' "$COMP/esp_lvgl_port/CMakeLists.txt"
    grep -q 'set(lvgl_ver 8.4.0)' "$COMP/esp_lvgl_port/CMakeLists.txt" || { echo "patching esp_lvgl_port failed"; exit 1; }
fi

if [ ! -d "$COMP/usb_host_uac" ]; then
    echo ">> usb_host_uac @ ${USB_SHA:0:7}"
    sparse_fetch https://github.com/espressif/esp-usb.git "$USB_SHA" "$TMP/usb" host/class/uac/usb_host_uac
    cp -r "$TMP/usb/host/class/uac/usb_host_uac" "$COMP/usb_host_uac"
    rm -rf "$COMP/usb_host_uac/"{examples,test_app,test_apps,host_test,idf_component.yml}
    # the registry normally injects the version macros (package_manager); define them by hand
    sed -i '/^include(package_manager)/d; /^cu_pkg_define_version/d' "$COMP/usb_host_uac/CMakeLists.txt"
    cat >> "$COMP/usb_host_uac/CMakeLists.txt" <<'CMK'
target_compile_definitions(${COMPONENT_LIB} PRIVATE USB_HOST_UAC_VER_MAJOR=1 USB_HOST_UAC_VER_MINOR=5 USB_HOST_UAC_VER_PATCH=1)
CMK
fi

echo "dependencies ready"
