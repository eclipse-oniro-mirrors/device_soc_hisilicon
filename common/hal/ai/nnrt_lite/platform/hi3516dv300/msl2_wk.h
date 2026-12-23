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

// msl2_wk.h — extract the embedded vendor NNIE .wk blob from a 3516 mslite
// MSL2 model without linking mslite/flatbuffers.
//
// Layout (verified against model_nnie.ms md5 4e10c74b… and the v28 board log
// "loading wk size=9081648"):
//   flatbuffer root table = MetaGraph
//   MetaGraph.nodes[0] (single Custom-ThirdPartyModel node).inputIndex[last]
//     -> Tensor.data (vector<uint8_t>) = raw .wk bytes
//
// Field ids used: MetaGraph nodes VT_NODES=16 (idx 6), allTensors VT_ALLTENSORS=18
// (idx 7); CNode inputIndex VT_INPUTINDEX=10 (idx 3); Tensor data VT_DATA=16 (idx 6).
#ifndef SVP_NNIE_MSL2_WK_H
#define SVP_NNIE_MSL2_WK_H

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>

namespace svp_nnie {

constexpr size_t MSL2_MIN_SIZE = 8U;
constexpr size_t MSL2_MAGIC_OFFSET = 4U;
constexpr size_t FLATBUFFER_OFFSET_SIZE = 4U;
constexpr size_t FLATBUFFER_U16_SIZE = 2U;
constexpr size_t FLATBUFFER_TABLE_HEADER_SIZE = 8U;
constexpr size_t FLATBUFFER_VECTOR_LEN_SIZE = 4U;
constexpr size_t FLATBUFFER_VT_SLOT_BASE = 4U;
constexpr size_t FLATBUFFER_VT_SLOT_WIDTH = 2U;
constexpr int FIELD_META_NODES = 6;
constexpr int FIELD_ALL_TENSORS = 7;
constexpr int FIELD_INPUT_INDEX = 3;
constexpr int FIELD_TENSOR_DATA = 6;
constexpr int FIELD_NODE_OP_TYPE = 0;
constexpr uint32_t BYTE_SHIFT_1 = 8U;
constexpr uint32_t BYTE_SHIFT_2 = 16U;
constexpr uint32_t BYTE_SHIFT_3 = 24U;

class Msl2Reader {
public:
    Msl2Reader(const uint8_t *buf, size_t size) : buf_(buf), size_(size)
    {
    }

    bool IsMsl2Model() const
    {
        static constexpr char msL2Magic[] = { 'M', 'S', 'L', '2' };
        if (buf_ == nullptr || size_ <= MSL2_MIN_SIZE) {
            return false;
        }
        for (size_t i = 0; i < sizeof(msL2Magic); ++i) {
            if (buf_[MSL2_MAGIC_OFFSET + i] != msL2Magic[i]) {
                return false;
            }
        }
        return true;
    }

    // Returns the embedded blob (pointer into buf_) and its size.
    // The provider accepts a single custom node only. Locate that node and
    // validate its operator type before following inputIndex[last] to the
    // embedded .wk tensor; size is deliberately not used as a discriminator.
    bool FindWk(const uint8_t **out, size_t *outSize) const
    {
        if (out == nullptr || outSize == nullptr || buf_ == nullptr || size_ < MSL2_MIN_SIZE) {
            return false;
        }
        const uint8_t *root = ReadRoot();
        if (root == nullptr) {
            return false;
        }
        const uint8_t *nodes = nullptr;
        const uint8_t *tensors = nullptr;
        uint32_t tensorCount = 0U;
        if (!ReadMetaGraph(root, &nodes, &tensors, &tensorCount)) {
            return false;
        }
        const uint8_t *tensor = nullptr;
        if (!FindLastInputTensor(nodes, tensors, tensorCount, &tensor)) {
            return false;
        }
        return ReadTensorData(tensor, out, outSize);
    }

private:
    const uint8_t *ReadRoot() const
    {
        if (!In(0U, FLATBUFFER_OFFSET_SIZE)) {
            return nullptr;
        }
        return Table(U32(buf_));
    }
    bool ReadMetaGraph(const uint8_t *root, const uint8_t **nodes, const uint8_t **tensors,
        uint32_t *tensorCount) const
    {
        if (root == nullptr || nodes == nullptr || tensors == nullptr || tensorCount == nullptr) {
            return false;
        }
        *nodes = VectorField(root, FIELD_META_NODES);
        *tensors = VectorField(root, FIELD_ALL_TENSORS);
        if (*nodes == nullptr || *tensors == nullptr) {
            return false;
        }
        uint32_t nodeCount = 0U;
        if (!ReadVecLen(*nodes, &nodeCount) || !ReadVecLen(*tensors, tensorCount)) {
            return false;
        }
        if (nodeCount != 1U || *tensorCount == 0U) {
            return false;
        }
        return VecFits(*nodes, nodeCount, FLATBUFFER_OFFSET_SIZE) &&
            VecFits(*tensors, *tensorCount, FLATBUFFER_OFFSET_SIZE);
    }
    bool FindLastInputTensor(const uint8_t *nodes, const uint8_t *tensors, uint32_t tensorCount,
        const uint8_t **tensor) const
    {
        if (nodes == nullptr || tensors == nullptr || tensor == nullptr) {
            return false;
        }
        const uint8_t *node = nullptr;
        if (!VecTableAt(nodes, 0U, &node) || !IsNnieNode(node)) {
            return false;
        }
        const uint8_t *index = VectorField(node, FIELD_INPUT_INDEX);
        if (index == nullptr) {
            return false;
        }
        uint32_t indexCount = 0U;
        if (!ReadVecLen(index, &indexCount) || indexCount == 0U ||
            !VecFits(index, indexCount, FLATBUFFER_OFFSET_SIZE)) {
            return false;
        }
        uint32_t last = 0U;
        if (!VecU32At(index, indexCount - 1U, &last) || last >= tensorCount) {
            return false;
        }
        return VecTableAt(tensors, last, tensor);
    }
    bool ReadTensorData(const uint8_t *tensor, const uint8_t **out, size_t *outSize) const
    {
        if (tensor == nullptr || out == nullptr || outSize == nullptr) {
            return false;
        }
        const uint8_t *data = VectorField(tensor, FIELD_TENSOR_DATA);
        if (data == nullptr) {
            return false;
        }
        uint32_t size = 0U;
        if (!ReadVecLen(data, &size) || size == 0U || !VecFits(data, size, 1U)) {
            return false;
        }
        const size_t dataOff = Off(data) + FLATBUFFER_VECTOR_LEN_SIZE;
        if (dataOff < Off(data) || !In(dataOff, size)) {
            return false;
        }
        *out = Ptr(dataOff);
        *outSize = size;
        return true;
    }
    bool In(size_t off, size_t length) const
    {
        return off <= size_ && length <= size_ - off;
    }
    bool ReadVecLen(const uint8_t *vec, uint32_t *length) const
    {
        if (vec == nullptr || length == nullptr || !In(Off(vec), FLATBUFFER_VECTOR_LEN_SIZE)) {
            return false;
        }
        *length = U32(vec);
        return true;
    }
    bool VecFits(const uint8_t *vec, uint32_t count, size_t elemSize) const
    {
        if (vec == nullptr || elemSize == 0U) {
            return false;
        }
        const size_t base = Off(vec);
        if (base > size_ || !In(base, FLATBUFFER_VECTOR_LEN_SIZE)) {
            return false;
        }
        const size_t body = base + FLATBUFFER_VECTOR_LEN_SIZE;
        if (body > size_) {
            return false;
        }
        return count <= (size_ - body) / elemSize;
    }
    bool VecElementPos(const uint8_t *vec, uint32_t index, size_t *pos) const
    {
        if (vec == nullptr || pos == nullptr) {
            return false;
        }
        const size_t base = Off(vec);
        if (base > size_ || !In(base, FLATBUFFER_VECTOR_LEN_SIZE)) {
            return false;
        }
        const size_t body = base + FLATBUFFER_VECTOR_LEN_SIZE;
        if (index > (std::numeric_limits<size_t>::max() - body) / FLATBUFFER_OFFSET_SIZE) {
            return false;
        }
        const size_t element = body + static_cast<size_t>(index) * FLATBUFFER_OFFSET_SIZE;
        if (!In(element, FLATBUFFER_OFFSET_SIZE)) {
            return false;
        }
        *pos = element;
        return true;
    }
    bool VecU32At(const uint8_t *vec, uint32_t index, uint32_t *value) const
    {
        uint32_t length = 0U;
        size_t pos = 0U;
        if (value == nullptr || !ReadVecLen(vec, &length) || index >= length ||
            !VecElementPos(vec, index, &pos) || !In(pos, FLATBUFFER_OFFSET_SIZE)) {
            return false;
        }
        *value = U32(Ptr(pos));
        return true;
    }
    bool VecTableAt(const uint8_t *vec, uint32_t index, const uint8_t **table) const
    {
        uint32_t rel = 0U;
        size_t pos = 0U;
        if (table == nullptr || !VecU32At(vec, index, &rel) || !VecElementPos(vec, index, &pos)) {
            return false;
        }
        if (rel > size_ - pos) {
            return false;
        }
        const uint8_t *ptr = Table(pos + rel);
        if (ptr == nullptr) {
            return false;
        }
        *table = ptr;
        return true;
    }
    bool StringAt(const uint8_t *table, int index, const char **text, uint32_t *length) const
    {
        if (table == nullptr || text == nullptr || length == nullptr) {
            return false;
        }
        const uint8_t *p = Field(table, index);
        if (p == nullptr) {
            return false;
        }
        const uint32_t rel = U32(p);
        if (rel > size_ - Off(p)) {
            return false;
        }
        const size_t stringOff = Off(p) + rel;
        if (!In(stringOff, FLATBUFFER_VECTOR_LEN_SIZE)) {
            return false;
        }
        const uint32_t stringLen = U32(Ptr(stringOff));
        const size_t bodyOff = stringOff + FLATBUFFER_VECTOR_LEN_SIZE;
        if (bodyOff < stringOff || !In(bodyOff, stringLen)) {
            return false;
        }
        *text = reinterpret_cast<const char *>(Ptr(bodyOff));
        *length = stringLen;
        return true;
    }
    static bool Contains(const char *text, uint32_t textLength, const char *needle)
    {
        const size_t needleLength = strlen(needle);
        if (needleLength == 0U || needleLength > textLength) {
            return false;
        }
        for (size_t i = 0U; i + needleLength <= textLength; ++i) {
            if (memcmp(text + i, needle, needleLength) == 0) {
                return true;
            }
        }
        return false;
    }
    bool IsNnieNode(const uint8_t *node) const
    {
        const char *opType = nullptr;
        uint32_t length = 0U;
        if (!StringAt(node, FIELD_NODE_OP_TYPE, &opType, &length)) {
            return false;
        }
        if (length == strlen("Custom-ThirdPartyModel") &&
            memcmp(opType, "Custom-ThirdPartyModel", length) == 0) {
            return true;
        }
        return Contains(opType, length, "NNIE");
    }
    uint16_t U16(const uint8_t *p) const
    {
        return static_cast<uint16_t>(p[0] | (p[1] << BYTE_SHIFT_1));
    }
    uint32_t U32(const uint8_t *p) const
    {
        uint32_t value = 0;
        for (size_t i = 0; i < FLATBUFFER_OFFSET_SIZE; ++i) {
            value |= static_cast<uint32_t>(p[i]) << (i * BYTE_SHIFT_1);
        }
        return value;
    }
    int32_t I32(const uint8_t *p) const
    {
        return static_cast<int32_t>(U32(p));
    }
    const uint8_t *Ptr(size_t off) const
    {
        return buf_ + off;
    }
    size_t Off(const uint8_t *p) const
    {
        return static_cast<size_t>(p - buf_);
    }

    bool ReadVtable(const uint8_t *table, size_t &vtBase, uint16_t &vtSize) const
    {
        if (table == nullptr) {
            return false;
        }
        const size_t tableOff = Off(table);
        if (tableOff > size_ || !In(tableOff, FLATBUFFER_TABLE_HEADER_SIZE)) {
            return false;
        }
        const int32_t vtOff = I32(table);
        if (vtOff <= 0) {
            return false;
        }
        const size_t vtDist = static_cast<size_t>(vtOff);
        if (vtDist > tableOff) {
            return false;
        }
        vtBase = tableOff - vtDist;
        if (!In(vtBase, FLATBUFFER_VECTOR_LEN_SIZE)) {
            return false;
        }
        vtSize = U16(Ptr(vtBase));
        return vtSize >= FLATBUFFER_VT_SLOT_BASE && In(vtBase, vtSize);
    }

    // Table at absolute offset; returns null if invalid.
    const uint8_t *Table(size_t off) const
    {
        if (!In(off, FLATBUFFER_TABLE_HEADER_SIZE)) {
            return nullptr;
        }
        size_t vtBase = 0U;
        uint16_t vtSize = 0U;
        if (!ReadVtable(Ptr(off), vtBase, vtSize)) {
            return nullptr;
        }
        return Ptr(off);
    }

    // Field at index (vtable slot id = idx * 2 + 4). Returns null when absent.
    // All fields read by this parser are 4-byte uoffsets, so require full width.
    const uint8_t *Field(const uint8_t *table, int index) const
    {
        if (table == nullptr || index < 0) {
            return nullptr;
        }
        size_t vtBase = 0U;
        uint16_t vtSize = 0U;
        if (!ReadVtable(table, vtBase, vtSize)) {
            return nullptr;
        }
        const size_t slotIndex = static_cast<size_t>(index);
        const size_t slot = FLATBUFFER_VT_SLOT_BASE + slotIndex * FLATBUFFER_VT_SLOT_WIDTH;
        if (slot > vtSize || vtSize - slot < FLATBUFFER_U16_SIZE) {
            return nullptr;
        }
        if (!In(vtBase + slot, FLATBUFFER_U16_SIZE)) {
            return nullptr;
        }
        const uint16_t fieldOff = U16(Ptr(vtBase + slot));
        if (fieldOff == 0U) {
            return nullptr;
        }
        const size_t tableOff = Off(table);
        if (!In(tableOff, fieldOff)) {
            return nullptr;
        }
        const size_t abs = tableOff + fieldOff;
        return In(abs, FLATBUFFER_OFFSET_SIZE) ? Ptr(abs) : nullptr;
    }

    const uint8_t *VectorField(const uint8_t *table, int index) const
    {
        const uint8_t *p = Field(table, index);
        if (p == nullptr) {
            return nullptr;
        }
        const uint32_t rel = U32(p);
        if (rel > size_ - Off(p)) {
            return nullptr;
        }
        const size_t off = Off(p) + rel;
        return In(off, FLATBUFFER_VECTOR_LEN_SIZE) ? Ptr(off) : nullptr;
    }

    const uint8_t *buf_;
    size_t size_;
};

}  // namespace svp_nnie

#endif  // SVP_NNIE_MSL2_WK_H
