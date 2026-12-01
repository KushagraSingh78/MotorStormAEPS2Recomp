#pragma once

#include "ps2_runtime.h"

#include <cstdint>

namespace msae::decomp::collision
{
    bool isEnabled();

    // Pure clean-room data structures matching Card 5 (0x264B30) memory layout.
    struct MeshTriangle
    {
        float plane[4]; // (nx, ny, nz, d) in mesh-local space
        float v[3][4];  // 3 triangle vertices (x, y, z, pad) in mesh-local space
    };

    struct PolyAdjList
    {
        uint32_t count = 0u;
        const uint32_t *neighbors = nullptr;
    };

    struct ContactPoint
    {
        float pos[4];    // contact position (x, y, z, w)
        float normal[4]; // contact normal (x, y, z) and plane d (raw) or penetration depth < 0 (final)
        uint32_t triIndex;
        uint32_t flags;
        uint32_t pad[2];
    };

    static_assert(sizeof(MeshTriangle) == 64u, "MeshTriangle must match 0x40-byte stride");
    static_assert(sizeof(ContactPoint) == 48u, "ContactPoint must match 0x30-byte stride");

    // 0x2628F8: 5-plane Cyrus-Beck segment clipper against a triangle prism
    // (face plane 0, back slab plane 1, and 3 Voronoi/bevel edge planes 2..4).
    void clipSegment5Planes(const float dA[5],
                            const float dB[5],
                            float outTNum[2],
                            float outTDen[2],
                            uint32_t outHitPlane[2]);

    // 0x264B30: Pure math core (unit-testable without full PS2Runtime).
    // Evaluates mesh-triangle vs convex-polyhedron contacts with shared-edge Voronoi
    // bevel smoothing and emits poly-local raw contacts + world-space best contacts.
    void evalMeshPolyCollision(const MeshTriangle *meshTris,
                               uint32_t numTris,
                               const float (*polyVerts)[4],
                               uint32_t numPolyVerts,
                               const PolyAdjList *polyAdj,
                               const float meshToPoly[16],
                               const float polyToWorld[16],
                               float slabThickness,
                               ContactPoint *rawContacts,
                               uint32_t *outRawCount,
                               ContactPoint *finalContacts,
                               uint32_t *outFinalCount,
                               uint32_t maxContacts);

    // Register Card 5 (0x264B30) hook on PS2Runtime when MSAE_DECOMP_COLLISION
    // (or MSAE_DECOMP_ALL) is enabled.
    void installHooks(PS2Runtime &runtime);
} // namespace msae::decomp::collision
