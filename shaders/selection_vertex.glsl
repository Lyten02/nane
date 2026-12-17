// Indexed before LOD/visibility compaction, including individual scatter placements.
layout(set=0, binding=7, std430) readonly buffer Selection { uint tags[]; };
layout(location=7) flat out uint selectionTag;
layout(constant_id=11) const bool picking = false;

bool selectedInstance(uint source) {
    // The click pass writes the original instance index, independent of the
    // current selection. Zero is background and one is the heightfield.
#ifdef NANE_EDGE_TERRAIN
    selectionTag = picking ? 1u : tags[0];
#else
    selectionTag = picking ? 2u + source : tags[1u + source];
#endif
    if (selectionTag != 0u) return true;
    // All vertices of an unselected instance in a mixed batch clip together.
    gl_Position = vec4(0.0, 0.0, -1.0, 1.0);
    return false;
}
