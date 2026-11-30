//
// Created by micha on 09/09/2026.
//

#include "Raymarcher.h"

#include <algorithm>
#include <cmath>
#include <iostream>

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

        std::vector<Mesh> meshes = std::vector<Mesh>();
        meshes.push_back(Mesh::generateQuad());
        quadModel = new Model(std::move(meshes));

        SetWorldBounds(glm::vec3(-100), glm::vec3(100));
        EnsureVolumeSized(glm::ivec3(1024));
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
    }

    // ---------------------------------------------------------------------------------------------------------
    // resources
    // ---------------------------------------------------------------------------------------------------------
    void Raymarcher::EnsureVolumeSized(glm::ivec3 newResolution) {
        resolution = newResolution;

        treeLevels.clear();
        treeLevels.resize(treeLevelCount);

        const float finestVoxelSize = (worldMax.x - worldMin.x) / static_cast<float>(resolution.x);
        const int finestGridBricks = (resolution.x + BRICK_CORE - 1) / BRICK_CORE;

        for (int levelIndex = 0; levelIndex < treeLevelCount; levelIndex++) {
            OctreeLevel& level = treeLevels[levelIndex];
            const int scale = 1 << levelIndex;                         // 1, 2, 4, 8, ...
            const glm::vec3 center = 0.5f * (worldMin + worldMax);
            level.voxelSize = finestVoxelSize * static_cast<float>(scale);
            level.brickGridResolution = finestGridBricks; // each level has the same amount of bricks, just double the size
            level.gridOrigin = center - glm::vec3(0.5f * level.GridSize()); // GridSize() = bricks * BRICK_CORE * voxelSize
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
        std::vector<BrickBox> pending;
        for (const auto& box : level.chunkDirty) if (!box.Empty()) pending.push_back(box);

        level.chunkGridDim = (glm::ivec3(level.brickGridResolution) + glm::ivec3(chunkBricks - 1)) / chunkBricks;

        level.chunkDirty.assign(static_cast<size_t>(level.chunkGridDim.x) * level.chunkGridDim.y * level.chunkGridDim.z, BrickBox{});
        for (const auto& box : pending) {
            // CPU side only, the GPU bits are already set
            glm::ivec3 c0 = box.min / chunkBricks, c1 = box.max / chunkBricks;
            for (int z = c0.z; z <= c1.z; z++)
            for (int y = c0.y; y <= c1.y; y++)
            for (int x = c0.x; x <= c1.x; x++) {
                glm::ivec3 c(x, y, z);
                glm::ivec3 lo = glm::max(box.min, c * chunkBricks);
                glm::ivec3 hi = glm::min(box.max, glm::min(c * chunkBricks + chunkBricks - 1, level.brickGridResolution - 1));
                BrickBox& d = level.chunkDirty[x + y * level.chunkGridDim.x + z * level.chunkGridDim.x * level.chunkGridDim.y];
                if (d.Empty()) { d.min = lo; d.max = hi; }
                else { d.min = glm::min(d.min, lo); d.max = glm::max(d.max, hi); }
            }
        }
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
        for (Primitive* p : primitives) {
            present[p] = true;
            if (slotOf.find(p) != slotOf.end()) continue;

            uint32_t s;
            if (!freePrimitiveSlots.empty()) { s = freePrimitiveSlots.back(); freePrimitiveSlots.pop_back(); }
            else { s = static_cast<uint32_t>(slots.size()); slots.emplace_back(); }
            slots[s] = PrimitiveSlot{};
            slots[s].used = true;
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
    void Raymarcher::UploadPrimitiveIndices(const std::vector<uint32_t>& indices) {
        primitiveIndexBuffer.Upload(indices);
        primitiveIndexBuffer.Bind();
        classifyShader->SetInt("primIndexCount", static_cast<int>(indices.size()));
    }

    // ---------------------------------------------------------------------------------------------------------
    // dirty tracking
    // ---------------------------------------------------------------------------------------------------------
    void Raymarcher::Fill(gl::Texture3D& r8Tex, glm::ivec3 origin, glm::ivec3 dim, float value) {
        fillShader->SetVec3("_Origin", glm::vec3(origin));
        fillShader->SetVec3("_Dim", glm::vec3(dim));
        fillShader->SetFloat("_Value", value);
        r8Tex.BindImage(0, GL_WRITE_ONLY);
        fillShader->Bind();
        glm::ivec3 g = Groups(dim);
        fillShader->Dispatch(g.x, g.y, g.z);
    }
    void Raymarcher::StampDirty(OctreeLevel& level, glm::ivec3 brickMin, glm::ivec3 brickMax) {
        brickMin = glm::max(brickMin, glm::ivec3(0));
        brickMax = glm::min(brickMax, level.brickGridResolution - 1);
        if (glm::any(glm::lessThan(brickMax, brickMin))) return; // outside the volume

        Fill(level.dirtyTex, brickMin, brickMax - brickMin + 1, 1.0f);

        // mirror on the CPU, per chunk, so finding work never needs a readback
        glm::ivec3 c0 = brickMin / chunkBricks, c1 = brickMax / chunkBricks;
        for (int z = c0.z; z <= c1.z; z++)
        for (int y = c0.y; y <= c1.y; y++)
        for (int x = c0.x; x <= c1.x; x++) {
            glm::ivec3 c(x, y, z);
            glm::ivec3 lo = glm::max(brickMin, c * chunkBricks);
            glm::ivec3 hi = glm::min(brickMax, c * chunkBricks + chunkBricks - 1);
            BrickBox& d = level.chunkDirty[x + y * level.chunkGridDim.x + z * level.chunkGridDim.x * level.chunkGridDim.y];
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
        Fill(level.dirtyTex, box.min, boxDim, 0.0f);
        glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT | GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
    }

    int Raymarcher::ProcessDirtyChunks(int maxChunks, glm::vec3 cameraPos) {
        struct DirtyChunk {
            int levelIndex;
            int chunkIndex;
        };
        std::vector<DirtyChunk> work;

        for (int i = 0; i < treeLevels.size(); i++) {
            auto& level = treeLevels[i];
            for (int l = 0; l < static_cast<int>(level.chunkDirty.size()); l++) {
                if (!level.chunkDirty[l].Empty()) {
                    work.push_back(DirtyChunk{i, l});
                }
            }
        }


        if (maxChunks > 0 && static_cast<int>(work.size()) > maxChunks) {
            // nearest chunks first; the rest keep their marks (GPU bits and CPU boxes) for later frames
            auto distance2 = [&](const DirtyChunk& chunk) {
                const auto& level = treeLevels[chunk.levelIndex];
                glm::vec3 centerVoxel = glm::vec3(level.chunkDirty[chunk.chunkIndex].min + level.chunkDirty[chunk.chunkIndex].max + 1) * (0.5f * BRICK_CORE);
                glm::vec3 d = level.gridOrigin + centerVoxel * level.voxelSize - cameraPos;
                return glm::dot(d, d);
            };
            std::sort(work.begin(), work.end(), [&](DirtyChunk& a, DirtyChunk& b) { return distance2(a) < distance2(b); });
            work.resize(maxChunks);
        }

        for (auto& chunk : work) {
            auto& level = treeLevels[chunk.levelIndex];
            BakeChunkBox(level, level.chunkDirty[chunk.chunkIndex]);
            level.chunkDirty[chunk.chunkIndex] = BrickBox{};
        }

        pendingDirtyChunks = 0;
        for (const auto& level : treeLevels)
            for (const auto& box : level.chunkDirty)
                if (!box.Empty()) pendingDirtyChunks++;

        lastChunksProcessed = static_cast<int>(work.size());
        if (!work.empty()) ReadBackFreeList();
        return lastChunksProcessed;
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

        Fill(level.dirtyTex, glm::ivec3(0), gridBricks, 1.0f);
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

        settleShader->SetInt("_GridBricks", gridBricks.x);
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
        ProcessDirtyChunks(0, glm::vec3(0));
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
        if (dirty || fullRebakeRequested) {
            Bake(primitives);
            return;
        }

        bool anyPending = false;
        for (auto& level : treeLevels)
            for (const auto& box : level.chunkDirty)
                if (!box.Empty()) { anyPending = true; break; }
        if (!anyPending) { lastChunksProcessed = 0; return; }

        bool timed = !m_partialQueryInFlight;
        if (timed) glQueryCounter(m_partialQuery[0], GL_TIMESTAMP);
        ProcessDirtyChunks(maxRebakeChunksPerFrame, cameraPos);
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

    void Raymarcher::SetWorldBounds(glm::vec3 min, glm::vec3 max) {
        worldMin = min;
        worldMax = max;
        MarkDirty();
    }
} // core