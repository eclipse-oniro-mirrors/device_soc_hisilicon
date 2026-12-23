/*
 * Copyright (c) 2026 Huawei Device Co., Ltd.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * E49: /proc/umap EEXIST compatibility interceptor.
 *
 * Source: Praypal/TOB-INFRA-P3-nnrt-l1-port @ a00cc965,
 *         nnie-backend/src/nnie_proc_compat.c (trimmed to the interposer).
 *
 * media_server/display service creates /proc/umap/* at boot. The closed-source
 * MPP modules treat osal_create_proc_entry() EEXIST as fatal (vb/sys/chnl/rgn
 * abort half-init, later gdc_mod_init SIGSEGVs). Return a self-contained fake
 * entry when the node already exists; otherwise call the real libhi_osal
 * function found after this library in the dlopen group.
 *
 * The service library is the dlopen root, so musl resolves the group's UND
 * osal_create_proc_entry against this definition first (eager binding). Do not
 * use RTLD_NEXT from a different library, and do not shrink the 256-byte entry:
 * the old 64-byte shared static entry caused a crash cascade.
 */
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define FAKE_ENTRY_SIZE 256
#define FAKE_NAME_MAX 49
#define NODE_OFF_HEADER 76
#define NODE_OFF_DISASM 88
#define PROC_PATH_MAX 256

static int BuildProcPath(char* dst, size_t dstSize, const char* name)
{
    static const char prefix[] = "/proc/umap/";
    size_t prefixLen = sizeof(prefix) - 1U;
    size_t nameLen = strlen(name);
    if (prefixLen + nameLen >= dstSize) {
        return -1;
    }
    for (size_t i = 0; i < prefixLen; ++i) {
        dst[i] = prefix[i];
    }
    for (size_t i = 0; i < nameLen; ++i) {
        dst[prefixLen + i] = name[i];
    }
    dst[prefixLen + nameLen] = '\0';
    return 0;
}

static void CopyProcName(char* dst, size_t dstSize, const char* src)
{
    size_t length = strlen(src);
    if (length >= dstSize) {
        length = dstSize - 1U;
    }
    for (size_t i = 0; i < length; ++i) {
        dst[i] = src[i];
    }
    dst[length] = '\0';
}

static int ProcNodeExists(const char* name)
{
    char path[PROC_PATH_MAX];
    if (name == NULL) {
        return 0;
    }
    if (BuildProcPath(path, sizeof(path), name) != 0) {
        return 0;
    }
    return access(path, F_OK) == 0;
}

typedef void* (*OsalCreateProcEntryFn)(const char* name, void* parent);

static void MakeNodeSelfReferential(char* entry, size_t offset)
{
    void** node = (void**)(entry + offset);
    node[0] = node;
    node[1] = node;
}

void* osal_create_proc_entry(const char* name, void* parent)
{
    static OsalCreateProcEntryFn g_realFn;
    if (g_realFn == NULL) {
        g_realFn = (OsalCreateProcEntryFn)dlsym(RTLD_NEXT, "osal_create_proc_entry");
    }

    if (name != NULL && ProcNodeExists(name)) {
        char* entry = (char*)calloc(1, FAKE_ENTRY_SIZE);
        if (entry != NULL) {
            CopyProcName(entry, FAKE_NAME_MAX + 1, name);
            MakeNodeSelfReferential(entry, NODE_OFF_HEADER);
            MakeNodeSelfReferential(entry, NODE_OFF_DISASM);
            if (fprintf(stderr, "[COMPAT] osal_create_proc_entry('%s'): exists -> reuse\n", name) < 0 ||
                fflush(stderr) != 0) {
                /* Logging is best effort. */
            }
            return entry;
        }
    }

    if (g_realFn != NULL) {
        return g_realFn(name, parent);
    }
    return NULL;
}
