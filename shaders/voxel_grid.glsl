// Logical coordinates stay local to the build volume. Only the surface SSBO
// wraps, so DDA rays still terminate at the logical boundary.
layout(push_constant) uniform VoxelWork {
    uvec4 batch; // clear (0), commit (2), or raster lanes per triangle (1/64); counts and physical origin
    vec4 originCell;
    uvec2 dirtyBounds;
} work;
uvec3 unpackVoxel(uint packed) { return uvec3(packed, packed >> 7, packed >> 14) & 127u; }
uint voxelIndex(ivec3 cell) {
    uint offset = work.batch.w;
    uvec3 p = (uvec3(cell) + unpackVoxel(offset)) & 127u;
    return p.x + 128u * (p.y + 128u * p.z);
}
