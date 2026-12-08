// lookup.glsl: shared by every shader that reads or writes a level's lookup texture
const uint LOOKUP_NOT_PRESENT = 0u; // never baked here; a zeroed texture starts like this
const uint LOOKUP_EMPTY       = 1u; // baked, no surface, outside
const uint LOOKUP_SOLID       = 2u; // baked, no surface, inside
const uint LOOKUP_PENDING     = 3u; // waiting to be (re)baked
const uint LOOKUP_DATA_BASE   = 4u; // value = LOOKUP_DATA_BASE + pool slot

bool lookupHasData(uint value) { return value >= LOOKUP_DATA_BASE; }

ivec3 poolBrickCoord(uint value, ivec3 poolGridDim) {
    int slot = int(value - LOOKUP_DATA_BASE);
    return ivec3(slot % poolGridDim.x, (slot / poolGridDim.x) % poolGridDim.y, slot / (poolGridDim.x * poolGridDim.y));
}

// The current RGBA32F lookup (xyz = pool texel origin, w = state) marks a brick that is waiting for its first bake
// after its level's box moved over it with w = -2. Rays fall back to the next coarser level there.
const float LOOKUP_W_PENDING = -2.0;
bool lookupIsPending(vec4 lookup) { return lookup.w < -1.5; }

// Toroidal (modulo) addressing: a level's box follows the camera, but its textures never move. Bricks are addressed
// relative to the box (0 .. gridBricks-1) and stored at (brick + wrapOffset) % gridBricks, where wrapOffset is the
// box's world brick origin modulo gridBricks. A brick that leaves the box frees exactly the texel that the brick
// entering on the opposite side needs, so moving the box never copies anything.
ivec3 wrapBrick(ivec3 brick, ivec3 wrapOffset, int gridBricks) {
    return (brick + wrapOffset) % gridBricks; // brick and wrapOffset are both in [0, gridBricks), so the sum is >= 0
}
