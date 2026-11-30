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