//
// Created by micha on 09/09/2026.
//

#include "Raymarcher.h"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <limits>

#include "../editor/Editor.h"
#include "../editor/EditorWindows/BenchmarkTool.h"

#define GL_GPU_MEMORY_INFO_TOTAL_AVAILABLE_MEMORY_NVX 0x9048
#define GL_GPU_MEMORY_INFO_CURRENT_AVAILABLE_MEMORY_NVX 0x9049

namespace core {
    namespace {
        glm::ivec3 Groups(glm::ivec3 dim) { return (dim + glm::ivec3(7)) / 8; }

        bool GeometryDiffers(const GPUPrimitive& a, const GPUPrimitive& b) {
            return a.position != b.position || a.rotation != b.rotation || a.scale != b.scale || a.data != b.data;
        }

        constexpr int SCRATCH_BYTES_PER_VOXEL = 8 + 8 + 1 + 2 + 2; // seed A + seed B (RGBA16F), sign (R8), id (R16UI), dist (R16F)
    }

    Raymarcher::Raymarcher() {
        glGenQueries(2, m_timeQuery);
        glGenQueries(2, m_partialQuery);

        gpuSlots.resize(1);
        gpuSlots[0].position.w = -1; // never bind an empty SSBO

        marchMaterial = new Material(
            "Assets/shaders/PostProcessing/viewSpace.vert",
            "Assets/shaders/raymarching/march.frag");
        materialLibrary = new RaymarchMaterialLibrary();
        debugSliceMaterial = new Material(
            "Assets/shaders/PostProcessing/viewSpace.vert",
            "Assets/shaders/debug/slice_view.frag");
        debugTextureMaterial = new Material(
            "Assets/shaders/PostProcessing/viewSpace.vert",
            "Assets/shaders/debug/texture_view.frag");

        noise2DShader = new ComputeShader("Assets/shaders/raymarching/noise2D.comp");
        noise3DShader = new ComputeShader("Assets/shaders/raymarching/noise3D.comp");

        BakeNoise(); // the terrain needs its noise from the first bake on, not only after "Rebake Noise"

        classifyShader = new ComputeShader("Assets/shaders/raymarching/classify.comp");
        jfaStepShader = new ComputeShader("Assets/shaders/raymarching/jfaStep.comp");
        jfaFinalizeShader = new ComputeShader("Assets/shaders/raymarching/jfaFinalize.comp");
        fillShader = new ComputeShader("Assets/shaders/raymarching/clear.comp");
        releaseShader = new ComputeShader("Assets/shaders/raymarching/release.comp");
        allocateShader = new ComputeShader("Assets/shaders/raymarching/allocate.comp");
        settleShader = new ComputeShader("Assets/shaders/raymarching/settle.comp");
        seedFixShader = new ComputeShader("Assets/shaders/raymarching/seedFix.comp");
        evictShader = new ComputeShader("Assets/shaders/raymarching/evict.comp");

        std::vector<Mesh> meshes = std::vector<Mesh>();
        meshes.push_back(Mesh::generateQuad());
        quadModel = new Model(std::move(meshes));

        EnsureVolumeSized(glm::ivec3(640));
    }
    Raymarcher::~Raymarcher() {
        glDeleteQueries(2, m_timeQuery);
        glDeleteQueries(2, m_partialQuery);

        delete marchMaterial;
        delete materialLibrary;
        delete debugSliceMaterial;
        delete debugTextureMaterial;
        delete quadModel;

        delete noise2DShader;
        delete noise3DShader;

        delete classifyShader;
        delete jfaStepShader;
        delete jfaFinalizeShader;
        delete fillShader;
        delete releaseShader;
        delete allocateShader;
        delete settleShader;
        delete seedFixShader;
        delete evictShader;
        if (freeListFence) glDeleteSync(freeListFence);
    }

    // ---------------------------------------------------------------------------------------------------------
    // resources
    // ---------------------------------------------------------------------------------------------------------
    void Raymarcher::EnsureVolumeSized(glm::ivec3 newResolution) {
        resolution = newResolution;

        treeLevels.clear();
        levelCount = std::clamp(levelCount, 1, 8); // march.frag has MAX_LEVELS = 8 lookup samplers
        levelRatio = std::max(levelRatio, 1.1f);
        treeLevels.resize(levelCount);

        const float finestVoxelSize = level0Size / static_cast<float>(resolution.x);
        const int finestGridBricks = (resolution.x + BRICK_CORE - 1) / BRICK_CORE;

        for (int levelIndex = 0; levelIndex < levelCount; levelIndex++) {
            OctreeLevel& level = treeLevels[levelIndex];
            const glm::vec3 center = volumeCenter;
            level.voxelSize = finestVoxelSize * std::pow(levelRatio, static_cast<float>(levelIndex)); // 1, r, r^2, ...
            level.brickGridResolution = finestGridBricks; // each level has the same amount of bricks, just levelRatio times bigger
            // the box sits on the level's brick lattice (anchored at world 0), so following the camera moves it in whole bricks
            level.originBrick = glm::ivec3(glm::floor(center / level.BrickSize())) - level.brickGridResolution / 2;
            level.gridOrigin = glm::vec3(level.originBrick) * level.BrickSize();
            EnsureLevelResourcesSized(level);
        }
        EnsureBrickPoolSized();
        ApplyBakeBudget();

        for (auto& slot : slots) slot.baked = false;
        dirty = true;

        // Final error check
        while (GLenum e = glGetError()) {
            std::cerr << "GL error after EnsureVolumeSized(): 0x" << std::hex << e << std::dec << std::endl;
        }
    }
    void Raymarcher::EnsureBrickPoolSized() {
        const glm::ivec3 poolTexelSize = brickPoolDim * BRICK_STORE;

        brickPoolTex = gl::Texture3D(poolTexelSize, gl::formats::R16F,  GL_LINEAR);
        brickIdTex   = gl::Texture3D(poolTexelSize, gl::formats::R16UI, GL_NEAREST);

        ResetFreeList();
    }
    void Raymarcher::EnsureLevelResourcesSized(OctreeLevel& level) {
        const glm::ivec3 gridBricks(level.brickGridResolution);
        const size_t brickCount = static_cast<size_t>(gridBricks.x) * gridBricks.y * gridBricks.z;

        std::vector<float> zeroLookup(brickCount * 4, 0.0f);
        std::vector<unsigned char> zeroBytes(brickCount, 0);
        level.lookupTex    = gl::Texture3D(gridBricks, gl::formats::RGBA32F, GL_NEAREST, zeroLookup.data());
        level.brickSignTex = gl::Texture3D(gridBricks, gl::formats::R8,      GL_NEAREST, zeroBytes.data());
        level.dirtyTex     = gl::Texture3D(gridBricks, gl::formats::R8,      GL_NEAREST, zeroBytes.data());
    }
    // Makes the pool bigger without losing anything: it only grows along z, so every slot keeps its pool coordinate
    // (x fastest, z slowest), the old texels are copied over and the free list gets the new slots. The bricks that
    // were dropped are unknown, so every level is rebaked in the background.
    void Raymarcher::GrowBrickPool() {
        const int maxZ = 2048 / BRICK_STORE; // GL_MAX_3D_TEXTURE_SIZE is at least 2048
        glm::ivec3 newDim = brickPoolDim;
        newDim.z = std::min(maxZ, brickPoolDim.z + std::max(brickPoolDim.z / 4, 8));
        if (newDim.z == brickPoolDim.z) return; // as big as it gets, the UI keeps showing the dropped bricks

        if (freeListFence) { glDeleteSync(freeListFence); freeListFence = nullptr; } // would report the old drops
        freeListStale = false;

        const int oldCapacity = GetPoolCapacity();
        glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT | GL_TEXTURE_UPDATE_BARRIER_BIT);
        const std::vector<GLuint> oldList = freeListBuffer.Read<GLuint>(2 + oldCapacity);
        const int freeCount = static_cast<int>(oldList[0]);

        const glm::ivec3 oldTexels = brickPoolDim * BRICK_STORE;
        gl::Texture3D newPool(newDim * BRICK_STORE, gl::formats::R16F, GL_LINEAR);
        gl::Texture3D newIds(newDim * BRICK_STORE, gl::formats::R16UI, GL_NEAREST);
        glCopyImageSubData(brickPoolTex.Id(), GL_TEXTURE_3D, 0, 0, 0, 0, newPool.Id(), GL_TEXTURE_3D, 0, 0, 0, 0,
                           oldTexels.x, oldTexels.y, oldTexels.z);
        glCopyImageSubData(brickIdTex.Id(), GL_TEXTURE_3D, 0, 0, 0, 0, newIds.Id(), GL_TEXTURE_3D, 0, 0, 0, 0,
                           oldTexels.x, oldTexels.y, oldTexels.z);
        brickPoolTex = std::move(newPool);
        brickIdTex = std::move(newIds);
        brickPoolDim = newDim;

        const int newCapacity = GetPoolCapacity();
        std::vector<GLuint> list(2 + newCapacity);
        int count = 0;
        for (int slot = newCapacity - 1; slot >= oldCapacity; slot--) list[2 + count++] = static_cast<GLuint>(slot);
        for (int i = 0; i < freeCount; i++) list[2 + count++] = oldList[2 + i];
        list[0] = static_cast<GLuint>(count);
        list[1] = 0; // droppedBricks
        freeListBuffer.Upload(list);
        poolSlotsUsed = newCapacity - count;
        droppedBricks = 0;

        for (OctreeLevel& level : treeLevels)
            StampDirty(level, glm::ivec3(0), glm::ivec3(level.brickGridResolution - 1), true);
        std::cout << "Brick pool full: grew to " << newDim.x << "x" << newDim.y << "x" << newDim.z << " bricks" << std::endl;
    }

    void Raymarcher::ResetFreeList() {
        const int capacity = GetPoolCapacity();
        std::vector<GLuint> data(2 + capacity);
        data[0] = static_cast<GLuint>(capacity); // freeCount
        data[1] = 0;                             // droppedBricks
        for (int i = 0; i < capacity; i++) data[2 + i] = static_cast<GLuint>(capacity - 1 - i); // pops hand out slot 0 first

        freeListBuffer.Upload(data);
        poolSlotsUsed = 0;
        droppedBricks = 0;
    }

    // Picks the chunk size (shared by all levels) from bakeBudgetMiB, then re-splits every level into chunks of that
    // size. Pending dirty marks survive: dirtyTex keeps its bits, only the CPU per-chunk boxes are rebuilt.
    void Raymarcher::ApplyBakeBudget() {
        if (treeLevels.empty()) return;

        double budgetBytes = static_cast<double>(std::max(bakeBudgetMiB, 1)) * 1024.0 * 1024.0;
        GLint availKb = 0;
        glGetIntegerv(GL_GPU_MEMORY_INFO_CURRENT_AVAILABLE_MEMORY_NVX, &availKb);
        while (glGetError() != GL_NO_ERROR) {} // the NVX query fails on other vendors, the budget alone is used then
        if (availKb > 0) {
            double currentScratch = static_cast<double>(scratchDim.x) * scratchDim.y * scratchDim.z * SCRATCH_BYTES_PER_VOXEL;
            budgetBytes = std::min(budgetBytes, 0.5 * (availKb * 1024.0 + currentScratch)); // never take more than half the free VRAM
        }

        // one chunk never needs to be bigger than the largest grid, which is level 0's (the finest)
        int side = static_cast<int>(std::cbrt(budgetBytes / SCRATCH_BYTES_PER_VOXEL));
        int maxGrid = std::max(treeLevels[0].brickGridResolution, 1);
        chunkBricks = std::clamp((side - 2 * HALO) / BRICK_CORE, 1, maxGrid);

        size_t mostChunks = 0;
        for (OctreeLevel& level : treeLevels) {
            RechunkLevel(level);
            mostChunks = std::max(mostChunks, level.chunkDirty.size());
        }

        // the coarse pass writes one flag per chunk of the level it runs on, so size the buffer for the biggest level
        chunkFlagsBuffer.Allocate(mostChunks * sizeof(GLuint));

        EnsureScratchSized();
    }

    // Splits one level into chunks of chunkBricks bricks per axis and moves its pending dirty boxes over.
    void Raymarcher::RechunkLevel(OctreeLevel& level) {
        std::vector<BrickBox> pending, pendingBackground;
        for (const auto& box : level.chunkDirty) if (!box.Empty()) pending.push_back(box);
        for (const auto& box : level.chunkBackground) if (!box.Empty()) pendingBackground.push_back(box);

        level.chunkGridDim = (glm::ivec3(level.brickGridResolution) + glm::ivec3(chunkBricks - 1)) / chunkBricks;

        level.chunkDirty.assign(static_cast<size_t>(level.chunkGridDim.x) * level.chunkGridDim.y * level.chunkGridDim.z, BrickBox{});
        level.chunkBackground.assign(level.chunkDirty.size(), BrickBox{});
        // CPU side only, the GPU bits are already set
        for (const auto& box : pending) MarkChunksDirty(level, box.min, box.max);
        for (const auto& box : pendingBackground) MarkChunksDirty(level, box.min, box.max, true);
    }
    void Raymarcher::EnsureScratchSized() {
        glm::ivec3 dim = glm::min(glm::ivec3(chunkBricks * BRICK_CORE + 2 * HALO), glm::ivec3(treeLevels[0].brickGridResolution * BRICK_CORE));
        if (dim == scratchDim && seedTexA.Id() != 0) return;
        scratchDim = dim;

        seedTexA = gl::Texture3D(scratchDim, gl::formats::RGBA16F, GL_NEAREST);
        seedTexB = gl::Texture3D(scratchDim, gl::formats::RGBA16F, GL_NEAREST);
        signTex = gl::Texture3D(scratchDim, gl::formats::R8, GL_NEAREST);
        idTex = gl::Texture3D(scratchDim, gl::formats::R16UI, GL_NEAREST);
        distTex = gl::Texture3D(scratchDim, gl::formats::R16F, GL_NEAREST);
        brickFlagsTex = gl::Texture3D(glm::ivec3(chunkBricks + 4), gl::formats::R8, GL_NEAREST);
        finalSeedTex = &seedTexA;
    }

    // ---------------------------------------------------------------------------------------------------------
    // primitives
    // ---------------------------------------------------------------------------------------------------------
    void Raymarcher::SyncPrimitiveSlots(const std::vector<Primitive*>& primitives) {
        // assert offsets
        static_assert(offsetof(GPUPrimitive, position) == 0);
        static_assert(offsetof(GPUPrimitive, rotation) == 16);
        static_assert(offsetof(GPUPrimitive, scale)    == 32);
        static_assert(offsetof(GPUPrimitive, data)     == 48);
        static_assert(offsetof(GPUPrimitive, color)    == 64);
        static_assert(sizeof(GPUPrimitive) == 80);

        std::unordered_map<Primitive*, bool> present;
        for (uint32_t order = 0; order < primitives.size(); order++) {
            Primitive* p = primitives[order];
            present[p] = true;
            auto found = slotOf.find(p);
            if (found != slotOf.end()) {
                slots[found->second].order = order; // removals earlier in the list shift it, the relative order stays
                continue;
            }

            uint32_t s;
            if (!freePrimitiveSlots.empty()) { s = freePrimitiveSlots.back(); freePrimitiveSlots.pop_back(); }
            else { s = static_cast<uint32_t>(slots.size()); slots.emplace_back(); }
            slots[s] = PrimitiveSlot{};
            slots[s].used = true;
            slots[s].order = order; // a reused slot can sit anywhere in slot order, the edit order comes from the scene
            slotOf[p] = s;
        }

        // removed primitives: their baked surface has to be cleared from the volume before the slot is reused
        for (auto it = slotOf.begin(); it != slotOf.end();) {
            if (present.count(it->first)) { ++it; continue; }
            PrimitiveSlot& slot = slots[it->second];
            if (slot.baked) {
                if (slot.unbounded) fullRebakeRequested = true;
                else if (autoRebake) StampDirtyWorld(slot.aabb);
                else dirty = true;
            }
            slot = PrimitiveSlot{};
            freePrimitiveSlots.push_back(it->second);
            it = slotOf.erase(it);
        }

        gpuSlots.assign(std::max<size_t>(slots.size(), 1), GPUPrimitive{});
        for (auto& g : gpuSlots) g.position.w = -1; // free slot
        for (const auto& [p, s] : slotOf) {
            gpuSlots[s] = p->GetGPUPrimitive();
            gpuSlots[s].color.w = static_cast<float>(materialLibrary->IndexOf(p->materialPath)); // read by march.frag
        }
    }
    void Raymarcher::UploadPrimitiveSlots() {
        primitivesBuffer.Upload(gpuSlots);
        primitivesBuffer.Bind();
    }
    // classify applies the operations (union, subtract, intersect) in list order, so every pass has to see the slots in
    // the same edit order: the scene's, not slot order (freed slots get reused) or slotOf's (unordered)
    void Raymarcher::UploadPrimitiveIndices(std::vector<uint32_t> indices) {
        std::sort(indices.begin(), indices.end(), [&](uint32_t a, uint32_t b) { return slots[a].order < slots[b].order; });
        primitiveIndexBuffer.Upload(indices);
        primitiveIndexBuffer.Bind();
        classifyShader->SetInt("primIndexCount", static_cast<int>(indices.size()));
    }

    // ---------------------------------------------------------------------------------------------------------
    // dirty tracking
    // ---------------------------------------------------------------------------------------------------------
    // wrapLevel: the texture is one of that level's brick grids, origin is a box-relative brick and gets wrapped
    void Raymarcher::Fill(gl::Texture3D& r8Tex, glm::ivec3 origin, glm::ivec3 dim, float value, const OctreeLevel* wrapLevel) {
        fillShader->SetVec3("_Origin", glm::vec3(origin));
        fillShader->SetVec3("_Dim", glm::vec3(dim));
        fillShader->SetFloat("_Value", value);
        fillShader->SetVec3("_WrapOffset", wrapLevel ? glm::vec3(wrapLevel->WrapOffset()) : glm::vec3(0.0f));
        fillShader->SetInt("_WrapSize", wrapLevel ? wrapLevel->brickGridResolution : 0);
        r8Tex.BindImage(0, GL_WRITE_ONLY);
        fillShader->Bind();
        glm::ivec3 g = Groups(dim);
        fillShader->Dispatch(g.x, g.y, g.z);
    }
    void Raymarcher::StampDirty(OctreeLevel& level, glm::ivec3 brickMin, glm::ivec3 brickMax, bool background) {
        brickMin = glm::max(brickMin, glm::ivec3(0));
        brickMax = glm::min(brickMax, level.brickGridResolution - 1);
        if (glm::any(glm::lessThan(brickMax, brickMin))) return; // outside the volume

        Fill(level.dirtyTex, brickMin, brickMax - brickMin + 1, 1.0f, &level);
        MarkChunksDirty(level, brickMin, brickMax, background);
    }
    // mirror of the dirty bits on the CPU, per chunk, so finding work never needs a readback (box already clipped)
    void Raymarcher::MarkChunksDirty(OctreeLevel& level, glm::ivec3 brickMin, glm::ivec3 brickMax, bool background) {
        std::vector<BrickBox>& boxes = background ? level.chunkBackground : level.chunkDirty;
        glm::ivec3 c0 = brickMin / chunkBricks, c1 = brickMax / chunkBricks;
        for (int z = c0.z; z <= c1.z; z++)
        for (int y = c0.y; y <= c1.y; y++)
        for (int x = c0.x; x <= c1.x; x++) {
            glm::ivec3 c(x, y, z);
            glm::ivec3 lo = glm::max(brickMin, c * chunkBricks);
            glm::ivec3 hi = glm::min(brickMax, c * chunkBricks + chunkBricks - 1);
            BrickBox& d = boxes[x + y * level.chunkGridDim.x + z * level.chunkGridDim.x * level.chunkGridDim.y];
            if (d.Empty()) { d.min = lo; d.max = hi; }
            else { d.min = glm::min(d.min, lo); d.max = glm::max(d.max, hi); }
        }
    }
    void Raymarcher::StampDirtyWorld(const AABB& bounds) {
        for (OctreeLevel& level : treeLevels) {
            // distances change up to the truncation distance (HALO) from the surface, one more brick can change
            // activity through the neighbour dilation, +1 voxel for the apron
            const float margin = level.voxelSize * static_cast<float>(HALO + BRICK_CORE + 1);
            const glm::vec3 voxelMin = (bounds.min - margin - level.gridOrigin) / level.voxelSize;
            const glm::vec3 voxelMax = (bounds.max + margin - level.gridOrigin) / level.voxelSize;
            StampDirty(level,
                       glm::ivec3(glm::floor(voxelMin / static_cast<float>(BRICK_CORE))),
                       glm::ivec3(glm::floor(voxelMax / static_cast<float>(BRICK_CORE))));
        }
    }

    // ---------------------------------------------------------------------------------------------------------
    // baking
    // ---------------------------------------------------------------------------------------------------------
    void Raymarcher::SetLevelUniforms(ComputeShader* shader, const OctreeLevel& level) {
        shader->SetVec3("_GridOrigin", level.gridOrigin);
        shader->SetFloat("_VoxelSize", level.voxelSize);
        shader->SetInt("_GridBricks", level.brickGridResolution);
        shader->SetVec3("_WrapOffset", glm::vec3(level.WrapOffset()));
    }
    void Raymarcher::SetCommonClassifyUniforms() {
        classifyShader->SetInt("_Octaves", octaves);
        classifyShader->SetFloat("_WarpStrength", warpStrength);
        classifyShader->SetFloat("_Lacunarity", lacunarity);
        classifyShader->SetFloat("_Persistence", persistence);
        classifyShader->SetFloat("_HeightScale", heightScale);
        classifyShader->SetFloat("_TerrainScale", terrainScale);
        classifyShader->SetFloat("_TerraceCount", terraceCount);
        classifyShader->SetFloat("_CliffSharpness", cliffSharpness);
        classifyShader->SetFloat("_DetailAmount", detailAmount);
        classifyShader->SetFloat("_OverhangStrength", overhangStrength);
        classifyShader->SetFloat("_OverhangScale", overhangScale);
        classifyShader->SetFloat("_CliffRoughness", cliffRoughness);
        classifyShader->SetTexture2D("_Noise2D", noise2DTex.Id());
        classifyShader->SetTexture3D("_Noise3D", noise3DTex.Id());
        classifyShader->SetFloat("_Noise2DFrequency", noise2DFrequency);
        classifyShader->SetFloat("_Noise3DFrequency", noise3DFrequency);
        classifyShader->SetInt("BRICK_CORE", BRICK_CORE);
    }

    // Rebakes the dirty bricks inside one box (at most one chunk): classify the box plus a HALO of context,
    // jump-flood within it, give back the old pool slots, allocate new ones and write the pool.
    void Raymarcher::BakeChunkBox(OctreeLevel& level, const BrickBox& box) {
        const float truncation = HALO * level.voxelSize;
        const glm::ivec3 boxDim = box.max - box.min + 1;

        // scratch region: the box's voxels (plus the apron) and HALO voxels around it, clipped to the volume
        glm::ivec3 vMin = glm::max(box.min * BRICK_CORE - HALO, glm::ivec3(0));
        glm::ivec3 vMax = glm::min((box.max + 1) * BRICK_CORE + HALO, glm::ivec3(level.brickGridResolution * BRICK_CORE));
        glm::ivec3 dim = vMax - vMin;
        glm::ivec3 flagOrigin = box.min - 2;
        glm::ivec3 flagDim = boxDim + 4;

        // only primitives that can reach the scratch region matter here
        glm::vec3 regionMin = level.gridOrigin + glm::vec3(vMin) * level.voxelSize - level.voxelSize;
        glm::vec3 regionMax = level.gridOrigin + glm::vec3(vMax) * level.voxelSize + level.voxelSize;
        std::vector<uint32_t> indices;
        for (uint32_t s = 0; s < slots.size(); s++) {
            const PrimitiveSlot& slot = slots[s];
            if (!slot.used) continue;
            if (slot.unbounded || (glm::all(glm::lessThanEqual(slot.aabb.min, regionMax)) &&
                                   glm::all(glm::greaterThanEqual(slot.aabb.max, regionMin))))
                indices.push_back(s);
        }
        UploadPrimitiveIndices(indices);

        Fill(brickFlagsTex, glm::ivec3(0), glm::ivec3(chunkBricks + 4), 0.0f);

        // ---- classify ----
        SetCommonClassifyUniforms();
        SetLevelUniforms(classifyShader, level);
        classifyShader->SetInt("_CoarsePass", 0);
        classifyShader->SetVec3("_ChunkVoxelOrigin", glm::vec3(vMin));
        classifyShader->SetVec3("_ChunkDim", glm::vec3(dim));
        classifyShader->SetVec3("_FlagOrigin", glm::vec3(flagOrigin));
        classifyShader->SetVec3("_FlagDim", glm::vec3(flagDim));
        classifyShader->SetVec3("_CoreBrickMin", glm::vec3(box.min));
        classifyShader->SetVec3("_CoreBrickMax", glm::vec3(box.max));
        classifyShader->Bind();
        seedTexA.BindImage(0, GL_WRITE_ONLY);
        signTex.BindImage(1, GL_WRITE_ONLY);
        brickFlagsTex.BindImage(2, GL_WRITE_ONLY);
        level.brickSignTex.BindImage(3, GL_WRITE_ONLY);
        idTex.BindImage(4, GL_WRITE_ONLY);
        distTex.BindImage(5, GL_WRITE_ONLY);
        glm::ivec3 g = Groups(dim);
        classifyShader->Dispatch(g.x, g.y, g.z);

        // ---- seed every sign change classify's |d| test missed (non-exact SDFs like terrain) ----
        seedFixShader->SetVec3("_ChunkDim", glm::vec3(dim));
        seedFixShader->SetVec3("_ChunkVoxelOrigin", glm::vec3(vMin));
        seedFixShader->SetVec3("_FlagOrigin", glm::vec3(flagOrigin));
        seedFixShader->SetVec3("_FlagDim", glm::vec3(flagDim));
        seedFixShader->SetInt("BRICK_CORE", BRICK_CORE);
        seedFixShader->Bind();
        seedTexA.BindImage(0, GL_READ_WRITE);
        signTex.BindImage(1, GL_READ_ONLY);
        distTex.BindImage(2, GL_READ_ONLY);
        brickFlagsTex.BindImage(3, GL_WRITE_ONLY);
        seedFixShader->Dispatch(g.x, g.y, g.z);

        // ---- JFA: seeds further than HALO are never trusted, so the steps start at HALO / 2 ----
        bool pingIsA = true;
        auto jfaPass = [&](int step) {
            gl::Texture3D& src = pingIsA ? seedTexA : seedTexB;
            gl::Texture3D& dst = pingIsA ? seedTexB : seedTexA;
            jfaStepShader->SetInt("_Step", step);
            jfaStepShader->SetVec3("_Resolution", glm::vec3(dim)); // bounds of the scratch region
            jfaStepShader->Bind();
            src.BindImage(0, GL_READ_ONLY);
            dst.BindImage(1, GL_WRITE_ONLY);
            jfaStepShader->Dispatch(g.x, g.y, g.z);
            pingIsA = !pingIsA;
        };
        jfaPass(1); // 1+JFA extra pass
        for (int step = HALO / 2; step >= 1; step /= 2) jfaPass(step);
        finalSeedTex = pingIsA ? &seedTexA : &seedTexB;

        glm::ivec3 bg = Groups(boxDim);
        freeListBuffer.Bind();

        // ---- release: dirty bricks give their old pool slot back ----
        releaseShader->SetVec3("_BoxMin", glm::vec3(box.min));
        releaseShader->SetVec3("_BoxDim", glm::vec3(boxDim));
        releaseShader->SetVec3("_PoolGridDim", glm::vec3(brickPoolDim));
        releaseShader->SetInt("BRICK_STORE", BRICK_STORE);
        SetLevelUniforms(releaseShader, level);
        releaseShader->Bind();
        level.dirtyTex.BindImage(0, GL_READ_ONLY);
        level.lookupTex.BindImage(1, GL_READ_ONLY);
        releaseShader->Dispatch(bg.x, bg.y, bg.z);
        glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); // pushes must land before the pops

        // ---- allocate ----
        allocateShader->SetVec3("_BoxMin", glm::vec3(box.min));
        allocateShader->SetVec3("_BoxDim", glm::vec3(boxDim));
        allocateShader->SetVec3("_FlagOrigin", glm::vec3(flagOrigin));
        allocateShader->SetVec3("_PoolGridDim", glm::vec3(brickPoolDim));
        allocateShader->SetInt("BRICK_STORE", BRICK_STORE);
        SetLevelUniforms(allocateShader, level);
        allocateShader->Bind();
        brickFlagsTex.BindImage(0, GL_READ_ONLY);
        level.lookupTex.BindImage(1, GL_WRITE_ONLY);
        level.dirtyTex.BindImage(2, GL_READ_ONLY);
        level.brickSignTex.BindImage(3, GL_READ_ONLY);
        allocateShader->Dispatch(bg.x, bg.y, bg.z);
        glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);

        // ---- finalize: one invocation per pool texel of the box's bricks ----
        SetLevelUniforms(jfaFinalizeShader, level);
        jfaFinalizeShader->SetVec3("_BoxMin", glm::vec3(box.min));
        jfaFinalizeShader->SetVec3("_BoxDim", glm::vec3(boxDim));
        jfaFinalizeShader->SetVec3("_ChunkVoxelOrigin", glm::vec3(vMin));
        jfaFinalizeShader->SetFloat("_Truncation", truncation);
        jfaFinalizeShader->SetInt("BRICK_CORE", BRICK_CORE);
        jfaFinalizeShader->SetInt("BRICK_STORE", BRICK_STORE);
        jfaFinalizeShader->Bind();
        finalSeedTex->BindImage(0, GL_READ_ONLY);
        signTex.BindImage(1, GL_READ_ONLY);
        brickPoolTex.BindImage(2, GL_WRITE_ONLY);
        level.lookupTex.BindImage(3, GL_READ_ONLY);
        idTex.BindImage(4, GL_READ_ONLY);
        brickIdTex.BindImage(5, GL_WRITE_ONLY);
        level.dirtyTex.BindImage(6, GL_READ_ONLY);
        glm::ivec3 fg = Groups(boxDim * BRICK_STORE);
        jfaFinalizeShader->Dispatch(fg.x, fg.y, fg.z);

        // these bricks are done
        Fill(level.dirtyTex, box.min, boxDim, 0.0f, &level);
        glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT | GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
    }

    // Two kinds of work. Chunks of changed primitives are all rebaked now (up to maxChunks), so a moving object never
    // shows half of its old and half of its new state. Bricks a camera-following box moved over are background work:
    // the coarser levels cover them meanwhile, so they're rebaked nearest first within backgroundBricks per frame,
    // a box that doesn't fit is cut into slices along its longest axis to keep every frame equally cheap.
    int Raymarcher::ProcessDirtyChunks(int maxChunks, int backgroundBricks, glm::vec3 cameraPos) {
        struct DirtyChunk {
            int levelIndex;
            int chunkIndex;
            bool background;
        };
        auto boxOf = [&](const DirtyChunk& chunk) -> BrickBox& {
            OctreeLevel& level = treeLevels[chunk.levelIndex];
            return chunk.background ? level.chunkBackground[chunk.chunkIndex] : level.chunkDirty[chunk.chunkIndex];
        };
        auto distance2 = [&](const DirtyChunk& chunk) {
            const OctreeLevel& level = treeLevels[chunk.levelIndex];
            const BrickBox& box = boxOf(chunk);
            glm::vec3 centerVoxel = glm::vec3(box.min + box.max + 1) * (0.5f * BRICK_CORE);
            glm::vec3 d = level.gridOrigin + centerVoxel * level.voxelSize - cameraPos;
            return glm::dot(d, d);
        };
        auto nearestFirst = [&](std::vector<DirtyChunk>& chunks) {
            std::sort(chunks.begin(), chunks.end(), [&](const DirtyChunk& a, const DirtyChunk& b) { return distance2(a) < distance2(b); });
        };

        std::vector<DirtyChunk> urgent, background;
        for (int i = 0; i < static_cast<int>(treeLevels.size()); i++) {
            const OctreeLevel& level = treeLevels[i];
            for (int c = 0; c < static_cast<int>(level.chunkDirty.size()); c++) {
                if (!level.chunkDirty[c].Empty()) urgent.push_back(DirtyChunk{i, c, false});
                if (!level.chunkBackground[c].Empty()) background.push_back(DirtyChunk{i, c, true});
            }
        }

        int processed = 0;

        // ---- changed primitives ----
        if (maxChunks > 0 && static_cast<int>(urgent.size()) > maxChunks) {
            nearestFirst(urgent); // the rest keep their marks (GPU bits and CPU boxes) for later frames
            urgent.resize(maxChunks);
        }
        for (const DirtyChunk& chunk : urgent) {
            BrickBox& box = boxOf(chunk);
            BakeChunkBox(treeLevels[chunk.levelIndex], box);
            box = BrickBox{};
            processed++;
        }

        // ---- box moves: coarsest level first, so the level every other one falls back to is complete again quickly,
        // flying fast then costs detail but never leaves holes; nearest first within a level ----
        const int coarsest = static_cast<int>(treeLevels.size()) - 1;
        std::sort(background.begin(), background.end(), [&](const DirtyChunk& a, const DirtyChunk& b) {
            const bool aFallback = a.levelIndex == coarsest, bFallback = b.levelIndex == coarsest;
            if (aFallback != bFallback) return aFallback;                         // the fallback level first: no holes
            if (a.levelIndex != b.levelIndex) return a.levelIndex < b.levelIndex; // then finest first
            return distance2(a) < distance2(b);                                   // nearest first within a level
        });
        long long budget = backgroundBricks > 0 ? backgroundBricks : std::numeric_limits<long long>::max();
        for (const DirtyChunk& chunk : background) {
            if (budget <= 0) break;
            BrickBox& box = boxOf(chunk);
            const glm::ivec3 dim = box.max - box.min + 1;
            const long long volume = static_cast<long long>(dim.x) * dim.y * dim.z;
            if (volume <= budget) {
                BakeChunkBox(treeLevels[chunk.levelIndex], box);
                box = BrickBox{};
                budget -= volume;
            } else {
                const int axis = (dim.x >= dim.y && dim.x >= dim.z) ? 0 : (dim.y >= dim.z ? 1 : 2);
                const long long layerBricks = volume / dim[axis];
                const int layers = static_cast<int>(std::max<long long>(1, budget / layerBricks)); // < dim[axis] here
                BrickBox slice = box;
                slice.max[axis] = box.min[axis] + layers - 1;
                BakeChunkBox(treeLevels[chunk.levelIndex], slice);
                box.min[axis] += layers; // the rest stays marked for the next frames
                budget -= layers * layerBricks;
            }
            processed++;
        }

        pendingDirtyChunks = 0;
        for (const auto& level : treeLevels) {
            for (const auto& box : level.chunkDirty) if (!box.Empty()) pendingDirtyChunks++;
            for (const auto& box : level.chunkBackground) if (!box.Empty()) pendingDirtyChunks++;
        }

        lastChunksProcessed = processed;
        // the free list header is only needed for the UI stats: reading it back waits for the GPU to finish every
        // bake of this frame, so UpdateDynamic refreshes it every few frames instead of after every batch
        if (processed > 0) freeListStale = true;
        return lastChunksProcessed;
    }

    // Non-blocking version of ReadBackFreeList for every frame: a direct read waits until the GPU finished every
    // frame queued so far (a hitch of a few frames), so the header goes through a staging buffer and a fence.
    void Raymarcher::PollFreeListStats() {
        if (freeListFence) {
            const GLenum state = glClientWaitSync(freeListFence, 0, 0);
            if (state != GL_ALREADY_SIGNALED && state != GL_CONDITION_SATISFIED) return; // the GPU isn't there yet
            glDeleteSync(freeListFence);
            freeListFence = nullptr;
            const std::vector<GLint> header = freeListStaging.Read<GLint>(2); // nothing writes it anymore: no wait
            poolSlotsUsed = GetPoolCapacity() - header[0];
            droppedBricks = header[1];
        }
        if (!freeListStale) return;
        freeListStale = false;

        if (freeListStaging.SizeBytes() < 2 * sizeof(GLint)) freeListStaging.Allocate(2 * sizeof(GLint));
        glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT); // the copy has to see the shaders' atomics
        glBindBuffer(GL_COPY_READ_BUFFER, freeListBuffer.Id());
        glBindBuffer(GL_COPY_WRITE_BUFFER, freeListStaging.Id());
        glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, 2 * sizeof(GLint));
        freeListFence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    }

    void Raymarcher::ReadBackFreeList() {
        const std::vector<GLint> header = freeListBuffer.Read<GLint>(2); // freeCount, droppedBricks
        poolSlotsUsed = GetPoolCapacity() - header[0];
        droppedBricks = header[1];
    }

    // Full rebake of every level. The parts that are shared by all levels (primitive slots, the brick pool's free
    // list, timing and stats) happen once here; everything that belongs to one level happens in BakeLevel.
    void Raymarcher::Bake(const std::vector<Primitive*>& primitives) {
        if (!m_queryInFlight) {
            glQueryCounter(m_timeQuery[0], GL_TIMESTAMP);
        }

        // everything is rebuilt, so the current state of every primitive becomes the baked state
        SyncPrimitiveSlots(primitives);
        for (const auto& [primitive, s] : slotOf) {
            PrimitiveSlot& slot = slots[s];
            slot.bakedGpu = gpuSlots[s];
            const std::optional<AABB> bounds = primitive->GetWorldBounds();
            slot.unbounded = !bounds.has_value();
            slot.aabb = bounds.value_or(AABB{});
            slot.baked = true;
        }
        UploadPrimitiveSlots();

        // the pool is shared by all levels: empty it once, before any level takes slots from it
        ResetFreeList();
        for (OctreeLevel& level : treeLevels) {
            level.chunkDirty.assign(level.chunkDirty.size(), BrickBox{});
            level.chunkBackground.assign(level.chunkBackground.size(), BrickBox{});
        }
        for (OctreeLevel& level : treeLevels) {
            BakeLevel(level);
        }
        ReadBackFreeList();

        GLint totalMemKb = 0, availMemKb = 0;
        glGetIntegerv(GL_GPU_MEMORY_INFO_TOTAL_AVAILABLE_MEMORY_NVX, &totalMemKb);
        glGetIntegerv(GL_GPU_MEMORY_INFO_CURRENT_AVAILABLE_MEMORY_NVX, &availMemKb);
        double usedMiB = (totalMemKb - availMemKb) / 1024.0;
        editor::editorWindows::BenchmarkTool::PushSample("VRAM used during bake (MiB)", usedMiB);

        dirty = false;
        fullRebakeRequested = false;

        if (!m_queryInFlight) {
            glQueryCounter(m_timeQuery[1], GL_TIMESTAMP);
            m_queryInFlight = true;
        }
    }

    // Full bake of one level: every brick is marked dirty, the coarse pass flags the chunks that may hold a surface
    // and settles the bricks of all other chunks, then the chunk pipeline bakes every flagged chunk.
    void Raymarcher::BakeLevel(OctreeLevel& level) {
        const glm::ivec3 gridBricks(level.brickGridResolution);
        const glm::ivec3& chunkGridDim = level.chunkGridDim;

        Fill(level.dirtyTex, glm::ivec3(0), gridBricks, 1.0f, &level);
        std::vector<GLuint> zeros(level.chunkDirty.size(), 0);
        chunkFlagsBuffer.Write(zeros);
        chunkFlagsBuffer.Bind();

        // ---- coarse pass: flag the chunks that may hold a surface, then settle the bricks of all other chunks ----
        // the coarse pass checks every primitive; uploaded per level because BakeChunkBox replaces the list per chunk
        std::vector<uint32_t> all;
        for (const auto& [p, s] : slotOf) all.push_back(s);
        UploadPrimitiveIndices(all);

        SetCommonClassifyUniforms();
        SetLevelUniforms(classifyShader, level);
        classifyShader->SetInt("_CoarsePass", 1);
        classifyShader->SetInt("_ChunkBricks", chunkBricks);
        classifyShader->SetVec3("_ChunkGridDim", glm::vec3(chunkGridDim));
        classifyShader->SetFloat("_CoarseMargin", coarseMargin);
        classifyShader->SetFloat("_Truncation", HALO * level.voxelSize);
        level.brickSignTex.BindImage(3, GL_WRITE_ONLY);
        classifyShader->Bind();
        glm::ivec3 g = Groups(gridBricks);
        classifyShader->Dispatch(g.x, g.y, g.z);
        glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);

        SetLevelUniforms(settleShader, level);
        settleShader->SetInt("_ChunkBricks", chunkBricks);
        settleShader->SetVec3("_ChunkGridDim", glm::vec3(chunkGridDim));
        level.brickSignTex.BindImage(0, GL_READ_ONLY);
        level.lookupTex.BindImage(1, GL_WRITE_ONLY);
        level.dirtyTex.BindImage(2, GL_WRITE_ONLY);
        settleShader->Bind();
        settleShader->Dispatch(g.x, g.y, g.z);
        classifyShader->SetInt("_CoarsePass", 0);
        glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT);

        const std::vector<GLuint> chunkFlags = chunkFlagsBuffer.Read<GLuint>(level.chunkDirty.size());

        for (int z = 0; z < chunkGridDim.z; z++) {
            for (int y = 0; y < chunkGridDim.y; y++) {
                for (int x = 0; x < chunkGridDim.x; x++) {
                    int i = x + y * chunkGridDim.x + z * chunkGridDim.x * chunkGridDim.y;
                    BrickBox box;
                    if (chunkFlags[i]) {
                        box.min = glm::ivec3(x, y, z) * chunkBricks;
                        box.max = glm::min(box.min + chunkBricks - 1, gridBricks - 1);
                    }
                    level.chunkDirty[i] = box;
                }
            }
        }

        // ---- chunk pipeline for every flagged chunk, no per-frame limit ----
        ProcessDirtyChunks(0, 0, glm::vec3(0));
    }

    // ---------------------------------------------------------------------------------------------------------
    // camera following
    // ---------------------------------------------------------------------------------------------------------
    // The box corner that centers a level on the camera, snapped to steps of followStepBricks of the level's bricks.
    glm::ivec3 Raymarcher::FollowOrigin(const OctreeLevel& level, glm::vec3 cameraPos) const {
        const float step = level.BrickSize() * static_cast<float>(std::max(followStepBricks, 1));
        const glm::ivec3 cameraStep = glm::ivec3(glm::floor(cameraPos / step));
        return cameraStep * std::max(followStepBricks, 1) - level.brickGridResolution / 2;
    }

    void Raymarcher::FollowCamera(glm::vec3 cameraPos) {
        for (OctreeLevel& level : treeLevels) {
            const glm::ivec3 target = FollowOrigin(level, cameraPos);
            if (target != level.originBrick) MoveLevel(level, target);
        }
    }

    // Moves a level's box without copying anything: with toroidal addressing every brick that stays keeps its texel,
    // and each brick that left hands its texel to the brick that entered on the opposite side. Those texels give
    // their pool slot back and turn pending (rays use the next coarser level there) until the chunk pipeline
    // rebakes them.
    void Raymarcher::MoveLevel(OctreeLevel& level, glm::ivec3 newOriginBrick) {
        const int n = level.brickGridResolution;
        const glm::ivec3 delta = newOriginBrick - level.originBrick;

        // ---- GPU: free the slots of the texels whose brick changed and mark them pending ----
        evictShader->SetVec3("_OldOrigin", glm::vec3(level.originBrick));
        evictShader->SetVec3("_NewOrigin", glm::vec3(newOriginBrick));
        evictShader->SetVec3("_OldWrap", glm::vec3(level.WrapOffset()));
        evictShader->SetVec3("_NewWrap", glm::vec3(((newOriginBrick % n) + n) % n)); // C++ % is defined for negatives
        evictShader->SetVec3("_PoolGridDim", glm::vec3(brickPoolDim));
        evictShader->SetInt("_GridBricks", n);
        evictShader->SetInt("BRICK_STORE", BRICK_STORE);
        evictShader->Bind();
        level.lookupTex.BindImage(0, GL_READ_WRITE);
        freeListBuffer.Bind();
        glm::ivec3 g = Groups(glm::ivec3(n));
        evictShader->Dispatch(g.x, g.y, g.z);
        glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);

        // ---- CPU: pending dirty boxes are box-relative, shift them into the new box (bricks that left are dropped) ----
        auto shiftBoxes = [&](std::vector<BrickBox>& boxes) {
            std::vector<BrickBox> shiftedBoxes;
            for (const BrickBox& box : boxes) {
                if (box.Empty()) continue;
                BrickBox shifted;
                shifted.min = glm::max(box.min - delta, glm::ivec3(0));
                shifted.max = glm::min(box.max - delta, glm::ivec3(n - 1));
                if (glm::all(glm::lessThanEqual(shifted.min, shifted.max))) shiftedBoxes.push_back(shifted);
            }
            boxes.assign(boxes.size(), BrickBox{});
            return shiftedBoxes;
        };
        const std::vector<BrickBox> pending = shiftBoxes(level.chunkDirty);
        const std::vector<BrickBox> pendingBackground = shiftBoxes(level.chunkBackground);

        level.originBrick = newOriginBrick;
        level.gridOrigin = glm::vec3(newOriginBrick) * level.BrickSize();

        // their GPU bits moved along
        for (const BrickBox& box : pending) MarkChunksDirty(level, box.min, box.max);
        for (const BrickBox& box : pendingBackground) MarkChunksDirty(level, box.min, box.max, true);

        // ---- the slab that entered on each axis gets baked. The bricks just inside the old edge are baked too: they
        // were baked without context beyond the old box edge (classify's region is clipped to the box), so their
        // distances within HALO of it and their activity (one brick of dilation) can be wrong ----
        const int edgeBricks = (HALO + BRICK_CORE - 1) / BRICK_CORE + 1;
        for (int axis = 0; axis < 3; axis++) {
            if (delta[axis] == 0) continue;
            glm::ivec3 lo(0), hi(n - 1);
            if (delta[axis] > 0) lo[axis] = std::max(n - delta[axis] - edgeBricks, 0);
            else hi[axis] = std::min(-delta[axis] - 1 + edgeBricks, n - 1);
            StampDirty(level, lo, hi, true); // background work: the coarser levels cover these bricks meanwhile
        }
    }

    // Materials only affect shading, never the baked volume: edits apply without a rebake. A new set of surface
    // snippets (or an edited snippet file) rebuilds the march program; if it doesn't compile the old one stays.
    void Raymarcher::UpdateMaterials() {
        materialLibrary->Update();
        if (!materialLibrary->ShaderChanged()) return;
        GLuint program = materialLibrary->BuildMarchProgram("Assets/shaders/PostProcessing/viewSpace.vert",
                                                            "Assets/shaders/raymarching/march.frag");
        if (!program) return;
        delete marchMaterial;
        marchMaterial = new Material(program);
    }

    void Raymarcher::UpdateDynamic(const std::vector<Primitive*>& primitives, glm::vec3 cameraPos) {
        SyncPrimitiveSlots(primitives); // also stamps the old bounds of removed primitives
        UpdateMaterials();

        for (const auto& [primitive, s] : slotOf) {
            PrimitiveSlot& slot = slots[s];
            const GPUPrimitive& current = gpuSlots[s];
            if (slot.baked && !GeometryDiffers(current, slot.bakedGpu)) continue; // unchanged (color doesn't need a rebake)

            if (!autoRebake) { dirty = true; continue; } // leave the baked state alone, "Rebake Now" does a full bake

            const std::optional<AABB> newBounds = primitive->GetWorldBounds();
            if (!newBounds || (slot.baked && slot.unbounded)) {
                fullRebakeRequested = true;
            } else {
                if (slot.baked) StampDirtyWorld(slot.aabb); // where it was becomes where it isn't
                StampDirtyWorld(*newBounds);                // where it wasn't becomes where it is
                // The primitive knows where it is at all times. It knows this because it knows where it isn't. By subtracting where it is from where it isn't, or where it isn't from where it is (whichever is greater), it obtains a difference, or deviation. The guidance subsystem uses deviations to generate corrective commands to drive the primitive from a position where it is to a position where it isn't, and arriving at a position where it wasn't, it now is. Consequently, the position where it is, is now the position that it wasn't, and it follows that the position that it was, is now the position that it isn't.
                // In the event that the position that it is in is not the position that it wasn't, the system has acquired a variation, the variation being the difference between where the primitive is, and where it wasn't. If variation is considered to be a significant factor, it too may be corrected by the GEA. However, the primitive must also know where it was.
                // The primitive's guidance computer scenario works as follows. Because a variation has modified some of the information the primitive has obtained, it is not sure just where it is. However, it is sure where it isn't, within reason, and it knows where it was. It now subtracts where it should be from where it wasn't, or vice-versa, and by differentiating this from the algebraic sum of where it shouldn't be, and where it was, it is able to obtain the deviation and its variation, which is called error.
            }

            slot.bakedGpu = current;
            slot.aabb = newBounds.value_or(AABB{});
            slot.unbounded = !newBounds.has_value();
            slot.baked = true;
        }

        UploadPrimitiveSlots();

        if (!autoRebake) return;
        // the boxes only follow while bricks get rebaked: without autoRebake the new bricks would stay pending
        if (followCamera) FollowCamera(cameraPos);
        if (dirty || fullRebakeRequested) {
            Bake(primitives);
            return;
        }

        PollFreeListStats();
        if (droppedBricks > 0) GrowBrickPool(); // a dropped brick renders as a hole until it's baked again

        bool anyPending = false;
        for (auto& level : treeLevels)
        {
            for (const auto& box : level.chunkDirty) if (!box.Empty()) { anyPending = true; break; }
            for (const auto& box : level.chunkBackground) if (!box.Empty()) { anyPending = true; break; }
        }
        if (!anyPending) { lastChunksProcessed = 0; return; }

        bool timed = !m_partialQueryInFlight;
        if (timed) glQueryCounter(m_partialQuery[0], GL_TIMESTAMP);
        ProcessDirtyChunks(maxRebakeChunksPerFrame, followBricksPerFrame, cameraPos);
        if (timed) {
            glQueryCounter(m_partialQuery[1], GL_TIMESTAMP);
            m_partialQueryInFlight = true;
        }
    }

    // ---------------------------------------------------------------------------------------------------------
    // noise
    // ---------------------------------------------------------------------------------------------------------
    void Raymarcher::EnsureNoiseResourcesSized() {
        noise2DTex = gl::Texture2D(noise2DResolution, gl::formats::R16F, GL_LINEAR, nullptr, GL_REPEAT);
        noise3DTex = gl::Texture3D(noise3DResolution, gl::formats::R16F, GL_LINEAR, nullptr, GL_REPEAT);
    }
    void Raymarcher::BakeNoise() {
        EnsureNoiseResourcesSized();

        // 2D noise
        noise2DShader->SetVec3("_Resolution", glm::vec3(noise2DResolution, 0));
        noise2DShader->SetInt("_Seed", static_cast<int>(noiseSeed));
        noise2DTex.BindImage(0, GL_WRITE_ONLY);
        noise2DShader->Bind();

        const int noise2DGX = (noise2DResolution.x + 7) / 8;
        const int noise2DGY = (noise2DResolution.y + 7) / 8;

        noise2DShader->Dispatch(noise2DGX,noise2DGY,1);

        glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);

        // 3D noise
        noise3DShader->SetVec3("_Resolution", glm::vec3(noise3DResolution));
        noise3DShader->SetInt("_Seed", static_cast<int>(noiseSeed));
        noise3DTex.BindImage(0, GL_WRITE_ONLY);
        noise3DShader->Bind();

        const int noise3DGX = (noise3DResolution.x + 7) / 8;
        const int noise3DGY = (noise3DResolution.y + 7) / 8;
        const int noise3DGZ = (noise3DResolution.z + 7) / 8;

        noise3DShader->Dispatch(noise3DGX,noise3DGY,noise3DGZ);

        glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
    }

    // ---------------------------------------------------------------------------------------------------------
    // rendering
    // ---------------------------------------------------------------------------------------------------------
    void Raymarcher::Render(GLuint targetFbo, GLuint sceneColorTex, GLuint sceneDepthTex, Camera* cam) {
        if (m_queryInFlight) {
            GLint available = 0;
            glGetQueryObjectiv(m_timeQuery[1], GL_QUERY_RESULT_AVAILABLE, &available);
            if (available) {
                GLuint64 startNs = 0, endNs = 0;
                glGetQueryObjectui64v(m_timeQuery[0], GL_QUERY_RESULT, &startNs);
                glGetQueryObjectui64v(m_timeQuery[1], GL_QUERY_RESULT, &endNs);
                GLuint64 elapsedNs = endNs - startNs;
                editor::editorWindows::BenchmarkTool::PushSample("Bake time",
                    static_cast<double>(elapsedNs) * 1e-6);
                m_queryInFlight = false;
            }
        }
        if (m_partialQueryInFlight) {
            GLint available = 0;
            glGetQueryObjectiv(m_partialQuery[1], GL_QUERY_RESULT_AVAILABLE, &available);
            if (available) {
                GLuint64 startNs = 0, endNs = 0;
                glGetQueryObjectui64v(m_partialQuery[0], GL_QUERY_RESULT, &startNs);
                glGetQueryObjectui64v(m_partialQuery[1], GL_QUERY_RESULT, &endNs);
                GLuint64 elapsedNs = endNs - startNs;
                editor::editorWindows::BenchmarkTool::PushSample("Partial rebake (ms)",
                    static_cast<double>(elapsedNs) * 1e-6);
                m_partialQueryInFlight = false;
            }
        }

        if (debug3D) {
            gl::Texture3D* dTex = nullptr;
            if (debugTex3D == dSignTex) dTex = &signTex;
            if (debugTex3D == dSeedTex) dTex = finalSeedTex;
            if (debugTex3D == dNoise3DTex) dTex = &noise3DTex;
            if (debugTex3D == dBrickFlagsTex) dTex = &brickFlagsTex;
            if (debugTex3D == dLookupTex) dTex = &treeLevels[0].lookupTex;
            if (debugTex3D == dDirtyTex) dTex = &treeLevels[0].dirtyTex;
            if (debugTex3D == dBrickPoolTex) dTex = &brickPoolTex;
            RenderDebugSlice(targetFbo, dTex);
            return;
        }

        if (debug2D) {
            gl::Texture2D* dTex = nullptr;
            if (debugTex2D == dNoise2DTex) dTex = &noise2DTex;
            RenderDebugTexture(targetFbo, dTex);
            return;
        }

        glBindFramebuffer(GL_FRAMEBUFFER, targetFbo);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

        marchMaterial->SetTexture2D("_MainTex", sceneColorTex);
        marchMaterial->SetTexture2D("_SceneDepth", sceneDepthTex);
        marchMaterial->SetTexture3D("_BrickPoolTex", brickPoolTex.Id());
        marchMaterial->SetTexture3D("_BrickIdTex", brickIdTex.Id());

        constexpr int MAX_LEVELS = 8; // same as march.frag

        const int levelCount = static_cast<int>(treeLevels.size());
        marchMaterial->SetInt("_LevelCount", levelCount);
        for (int levelIndex = 0; levelIndex < MAX_LEVELS; levelIndex++) {
            const OctreeLevel& level = treeLevels[std::min(levelIndex, levelCount - 1)];
            const std::string index = "[" + std::to_string(levelIndex) + "]";
            marchMaterial->SetVec3("_LevelGridOrigin" + index, level.gridOrigin);
            marchMaterial->SetFloat("_LevelVoxelSize" + index, level.voxelSize);
            marchMaterial->SetInt("_LevelGridBricks" + index, level.brickGridResolution);
            marchMaterial->SetVec3("_LevelWrapOffset" + index, glm::vec3(level.WrapOffset()));
            marchMaterial->SetTexture3D("_LookupTex" + std::to_string(levelIndex), level.lookupTex.Id());
        }
        marchMaterial->SetInt("_ForceLevel", forceLevel);
        marchMaterial->SetInt("_ShowLevels", showLevels ? 1 : 0);

        marchMaterial->SetVec3("_PoolResolution", glm::vec3(brickPoolDim * BRICK_STORE));
        marchMaterial->SetInt("BRICK_CORE", BRICK_CORE);
        marchMaterial->SetInt("BRICK_STORE", BRICK_STORE);

        marchMaterial->SetMat4("_InvView", glm::inverse(cam->GetView()));
        marchMaterial->SetMat4("_InvProj", glm::inverse(cam->GetProjection()));
        marchMaterial->SetVec3("_CameraPos", cam->gameObject->transform.position);
        marchMaterial->SetFloat("_Far", cam->farPlane);

        marchMaterial->SetInt("_MaxSteps", maxSteps);
        marchMaterial->SetFloat("_MaxDist", maxDist);
        marchMaterial->SetFloat("_SurfDist", surfDist);
        marchMaterial->SetFloat("_ColorBlend", colorBlend);
        marchMaterial->SetFloat("_Time", static_cast<float>(glfwGetTime()));

        // the baked ids index the primitive slots; UpdateDynamic re-uploads them every frame so color edits show without a rebake
        marchMaterial->SetInt("primitiveCount", static_cast<int>(gpuSlots.size()));
        primitivesBuffer.Bind();

        marchMaterial->Bind();
        materialLibrary->Bind(marchMaterial->GetShaderProgram());
        quadModel->render();

        glBindFramebuffer(GL_FRAMEBUFFER, 0);

        GLint totalMemKb = 0, availMemKb = 0;
        glGetIntegerv(GL_GPU_MEMORY_INFO_TOTAL_AVAILABLE_MEMORY_NVX, &totalMemKb);
        glGetIntegerv(GL_GPU_MEMORY_INFO_CURRENT_AVAILABLE_MEMORY_NVX, &availMemKb);
        double usedMiB = (totalMemKb - availMemKb) / 1024.0;
        editor::editorWindows::BenchmarkTool::PushSample("VRAM used during render (MiB)", usedMiB);
    }
    void Raymarcher::RenderDebugSlice(GLuint targetFbo, gl::Texture3D* textureToView) {
        glBindFramebuffer(GL_FRAMEBUFFER, targetFbo);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glDisable(GL_DEPTH_TEST);

        debugSliceMaterial->SetTexture3D("_Volume", textureToView->Id());
        debugSliceMaterial->SetFloat("_SliceZ", static_cast<float>(sliceZ) / static_cast<float>(resolution.z));
        debugSliceMaterial->SetInt("_Mode", mode);
        debugSliceMaterial->SetFloat("_DisplayScale", displayScale);
        debugSliceMaterial->Bind();
        quadModel->render();

        glEnable(GL_DEPTH_TEST);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
    }
    void Raymarcher::RenderDebugTexture(GLuint targetFbo, gl::Texture2D* textureToView) {
        glBindFramebuffer(GL_FRAMEBUFFER, targetFbo);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glDisable(GL_DEPTH_TEST);

        debugTextureMaterial->SetTexture2D("_Texture", textureToView->Id());
        debugTextureMaterial->SetInt("_Mode", mode);
        debugTextureMaterial->SetFloat("_DisplayScale", displayScale);
        debugTextureMaterial->Bind();
        quadModel->render();

        glEnable(GL_DEPTH_TEST);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
    }
} // core