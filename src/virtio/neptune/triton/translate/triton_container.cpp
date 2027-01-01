/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Read and rebuild D3D12 shader containers with dxbc-spirv. DXIL shaders use
 * the DXBC container format.
 */

#include "triton_container.h"

#include <stdlib.h>

#include <vector>

#include "dxbc/dxbc_container.h"
#include "dxbc/dxbc_signature.h"

using namespace dxbc_spv;

static util::FourCC get_tag(UINT fourcc)
{
    return util::FourCC(char(fourcc), char(fourcc >> 8), char(fourcc >> 16), char(fourcc >> 24));
}

static void *copy_data(const std::vector<unsigned char> &data, size_t offset, size_t *size)
{
    *size = data.size() - offset;
    void *copy = malloc(*size);
    if (copy)
        memcpy(copy, data.data() + offset, *size);
    return copy;
}

size_t
triton_get_container_size(const void *data)
{
    /* A program part can be shorter than a container's header: the magic
     * says whether the rest of one is there to read. */
    dxbc::FileHeader header = { };
    if (*(const UINT *)data != TRITON_FOURCC('D', 'X', 'B', 'C') ||
        !dxbc::Container::readFileHeader(util::ByteReader(data, sizeof(header)), header))
        return 0;
    return header.fileSize;
}

void *
triton_build_container(const TRITON_CONTAINER_PART *parts, UINT count, size_t *size)
{
    std::vector<dxbc::RawChunk> chunks(count);
    for (UINT i = 0; i < count; i++) {
        chunks[i].tag = get_tag(parts[i].fourcc);
        chunks[i].data = parts[i].data;
        chunks[i].size = parts[i].size;
    }

    dxbc::ContainerInfo info = { };
    info.rawChunks = chunks.data();
    info.rawChunkCount = chunks.size();

    util::ByteWriter writer;
    if (!dxbc::buildContainer(writer, info))
        return nullptr;
    return copy_data(std::move(writer).extract(), 0, size);
}

const void *
triton_find_container_part(const void *data, size_t size, UINT fourcc, size_t *part_size)
{
    const dxbc::Container container(data, size);
    if (!container)
        return nullptr;

    const util::ByteReader chunk = container.findChunk(get_tag(fourcc));
    if (!chunk || chunk.getSize() < sizeof(dxbc::ChunkHeader))
        return nullptr;
    if (part_size)
        *part_size = chunk.getSize() - sizeof(dxbc::ChunkHeader);
    return chunk.getData(sizeof(dxbc::ChunkHeader));
}

bool
triton_sign_container(void *data, size_t size)
{
    return dxbc::signContainer(data, size);
}

void *
triton_build_input_signature_part(const char *const *names, const UINT *indices, const UINT *registers, UINT count,
                                  size_t *size)
{
    dxbc::Signature signature(util::FourCC("ISGN"));
    for (UINT i = 0; i < count; i++) {
        signature.add(dxbc::SignatureEntry(names[i], indices[i], registers[i], 0, 0xF | 0xF << 8,
                                           dxbc::SignatureSysval::eNone, ir::ScalarType::eF32));
    }

    util::ByteWriter writer;
    if (!signature.write(writer))
        return nullptr;
    return copy_data(std::move(writer).extract(), sizeof(dxbc::ChunkHeader), size);
}
