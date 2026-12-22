#!/usr/bin/env python3
# Copyright (C) 2026 HiHope Open Source Organization .
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

# Nearlink (nearlink_dk_3863) product patch. This file is copied over the
# SDK's config_patch_nearlink.py by the build, so it is the single place
# where the product shaping happens. Two duties, decoupled on purpose:
#   1. Always: trim the WiFi access stack and the dedicated AT command
#      sets, and link the product archive, so the firmware stays small in
#      both forms.
#   2. Only when ENABLE_PRODUCT_CONFIG_PATCH=true (the explicit
#      pure-takeover build): remove AT_COMMAND so main.c does not start
#      the SDK AT engine. With the switch omitted the engine stays
#      compiled in, hdc_lite boots in standby, and AT^HDC_LITE=1|0
#      switches engines at runtime.

import os

# Removed from ws63-liteos-app: WiFi access stack and the WiFi/radar/plt AT
# command sets. CONFIG_AT_SUPPORT_PLT is turned off in the product menuconfig
# accordingly (main.c includes at_plt_cmd_register.h only while it is on).
# bt_at stays: prebuilt BT host libs reference its registration interface.
_APP_TRIM_COMPONENTS = ("wpa_supplicant", "wifi_service", "wifi_at",
                        "plt_at", "radar_at")


def patch_target(target):
    if "ws63-liteos-app" not in target:
        return
    app = target["ws63-liteos-app"]

    # Link the product archive (ai_sample + its SYS_RUN entry).
    if "product" not in app["ram_component"]:
        app["ram_component"] += ["product"]

    # Trim components by exact name; '-:name' removal directives are kept
    # as is (dropping one would re-add the component).
    kept = []
    removed = []
    for comp in app["ram_component"]:
        if comp.startswith("-:"):
            kept.append(comp)
            continue
        name = comp.split(":")[-1]
        if name in _APP_TRIM_COMPONENTS:
            removed.append(name)
            continue
        kept.append(comp)
    if removed:
        app["ram_component"] = kept
        print("  [nearlink patch] trimmed from ws63-liteos-app: "
              + ", ".join(sorted(set(removed))))

    # Defines: smaller lwIP shell and mbedtls tables (engine independent).
    defines = app.setdefault("defines", [])
    if "MBEDTLS_HARDEN_OPEN" in defines:
        defines.remove("MBEDTLS_HARDEN_OPEN")
        print("  [nearlink patch] removed MBEDTLS_HARDEN_OPEN from ws63-liteos-app")
    if "LWIP_ENABLE_BASIC_SHELL_CMD" not in defines:
        defines.append("LWIP_ENABLE_BASIC_SHELL_CMD=0")

    # SDK AT engine removal: only the explicit pure-takeover build.
    if os.getenv("ENABLE_PRODUCT_CONFIG_PATCH") == "true":
        if "AT_COMMAND" in app["defines"]:
            app["defines"].remove("AT_COMMAND")
            print("  [nearlink patch] removed AT_COMMAND from ws63-liteos-app"
                  " (pure takeover)")
