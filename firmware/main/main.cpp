/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include <smooth_ui_toolkit.hpp>
#include <uitk/short_namespace.hpp>
#include <mooncake_log.h>
#include <hal/hal.h>
#include <carechan/carechan.h>
#include <nvs.h>

using namespace smooth_ui_toolkit;

extern "C" void app_main(void)
{
    mclog::set_level(mclog::level_info);
    mclog::set_time_format(mclog::time_format_unix_milliseconds);

    GetHAL().init();
    carechan_apply_env();
    carechan_start();

    // ponytail: NVS 可能已存 idle_lv=2，蓋過代碼預設 0
    nvs_handle_t nvs;
    if (nvs_open("xiaozhi", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_i32(nvs, "idle_lv", 0);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
    ui_hal::on_delay([](uint32_t ms) { GetHAL().delay(ms); });
    ui_hal::on_get_tick([]() { return GetHAL().millis(); });

    GetHAL().startXiaozhi();  // never returns
}
