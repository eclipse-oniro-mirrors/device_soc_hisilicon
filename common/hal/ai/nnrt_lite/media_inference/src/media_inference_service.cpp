/*
 * Copyright (c) 2026 Huawei Device Co., Ltd.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <cstdlib>
#include <memory>

#include "inference_server.h"

namespace {

std::shared_ptr<ohos::ai::inference::InferenceServer> g_server;

}  // namespace

// Preloaded into the existing Media process by /bin/media_server_ai_inference. The
// constructor only starts the private inference endpoint; the platform
// executor is created by the selected SoC library and stays lazy on the first
// LOAD so Media keeps ownership of MPP and the accelerator stack.
__attribute__((constructor)) static void StartMediaInferenceService()
{
    const char* socketPath = getenv("NNRT_MEDIA_SOCKET");
    if (socketPath == nullptr || socketPath[0] == '\0') {
        socketPath = "/data/nnrt_media.sock";
    }
    auto executor = ohos::ai::inference::CreatePlatformExecutor();
    if (executor == nullptr) {
        return;
    }
    g_server = std::make_shared<ohos::ai::inference::InferenceServer>(executor);
    static_cast<void>(g_server->Start(socketPath));
}

__attribute__((destructor)) static void StopMediaInferenceService()
{
    if (g_server != nullptr) {
        g_server->Stop();
    }
}
