// Standalone clean-room host unit tests for all 8 decompiled Graphics & Audio
// EE pipeline modules (msae_camera, msae_culling, msae_render_buckets,
// msae_postfx, msae_music_stream, msae_audio_3d, msae_voice_mixer, msae_reverb).

#include "msae_audio_3d.h"
#include "msae_camera.h"
#include "msae_collision.h"
#include "msae_culling.h"
#include "msae_decomp_common.h"
#include "msae_music_stream.h"
#include "msae_postfx.h"
#include "msae_render_buckets.h"
#include "msae_reverb.h"
#include "msae_voice_mixer.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace
{
    int g_failures = 0;

    void check(bool cond, const char *name, const char *detail)
    {
        if (!cond)
        {
            std::fprintf(stderr, "[FAIL] %s: %s\n", name, detail);
            ++g_failures;
        }
    }

    void checkNear(float got, float expected, float tol, const char *name, const char *detail)
    {
        if (std::fabs(got - expected) > tol)
        {
            std::fprintf(stderr, "[FAIL] %s (%s): got=%g expected=%g tol=%g\n",
                         name, detail, static_cast<double>(got), static_cast<double>(expected), static_cast<double>(tol));
            ++g_failures;
        }
    }

    void testCameraModule()
    {
        // 1. Perspective matrix (0x248CD8)
        float mat[16] = {};
        msae::decomp::camera::buildPerspectiveMatrix(mat, -2.0f, 2.0f, -1.0f, 1.0f, 0.5f, 100.5f);
        checkNear(mat[0], 0.25f, 1e-6f, "camera_248CD8", "m[0] = 2n/(r-l)");
        checkNear(mat[5], 0.50f, 1e-6f, "camera_248CD8", "m[5] = 2n/(t-b)");
        checkNear(mat[8], 0.0f, 1e-6f, "camera_248CD8", "m[8] symmetric");
        checkNear(mat[9], 0.0f, 1e-6f, "camera_248CD8", "m[9] symmetric");
        checkNear(mat[10], -1.01f, 1e-5f, "camera_248CD8", "m[10] = (n+f)/(n-f)");
        checkNear(mat[11], -1.0f, 1e-6f, "camera_248CD8", "m[11] = -1");
        checkNear(mat[14], -1.005f, 1e-5f, "camera_248CD8", "m[14] = 2nf/(n-f)");

        // 2. Frustum + guard-band plane blocks (0x280938)
        float frustum[16] = {};
        float guard[16] = {};
        const float fovY = 1.04719755f; // 60 deg
        const float aspect = 16.0f / 9.0f;
        msae::decomp::camera::buildFrustumPlaneBlocks(frustum, guard, fovY, aspect, 640.0f, 512.0f);

        // Col 0 and Col 1 are left/right planes: x components opposite, z components equal & negative.
        checkNear(frustum[0], -frustum[1], 1e-6f, "camera_280938", "left/right x symmetry");
        checkNear(frustum[8], frustum[9], 1e-6f, "camera_280938", "left/right z equal");
        check(frustum[8] < 0.0f, "camera_280938", "left/right z negative");
        // Col 2 and Col 3 are top/bottom planes: y components opposite, cos(30deg) = 0.8660254.
        checkNear(frustum[6], 0.8660254f, 1e-5f, "camera_280938", "top plane cos(30)");
        checkNear(frustum[7], -0.8660254f, 1e-5f, "camera_280938", "bottom plane -cos(30)");
        checkNear(frustum[10], -0.5f, 1e-5f, "camera_280938", "top plane -sin(30)");
        // Guard-band planes are wider than frustum planes (larger |sin|, smaller cos).
        check(guard[0] < frustum[0], "camera_280938", "guard-band horizontal wider than frustum");
        check(guard[6] < frustum[6], "camera_280938", "guard-band vertical wider than frustum");
    }

    void testCullingModule()
    {
        // 1. Frustum corner cull (0x253448)
        const float identity[16] = {
            1, 0, 0, 0,
            0, 1, 0, 0,
            0, 0, 1, 0,
            0, 0, 0, 1};
        // Simple inward-pointing frustum planes around +Z axis (x <= z, -x <= z, y <= z, -y <= z)
        const float planes[4][4] = {
            {1.0f, 0.0f, 1.0f, 0.0f},
            {-1.0f, 0.0f, 1.0f, 0.0f},
            {0.0f, 1.0f, 1.0f, 0.0f},
            {0.0f, -1.0f, 1.0f, 0.0f}};

        // Box fully visible at z in [10, 12]
        const float visCorners[8][4] = {
            {-1, -1, 10, 1}, {1, -1, 10, 1}, {-1, 1, 10, 1}, {1, 1, 10, 1},
            {-1, -1, 12, 1}, {1, -1, 12, 1}, {-1, 1, 12, 1}, {1, 1, 12, 1}};
        float minZ = -1.0f;
        const uint32_t vis = msae::decomp::culling::frustumCullCorners(
            identity, planes, 0.5f, 100.0f, visCorners, 8u, nullptr, &minZ);
        check(vis == 1u, "cull_253448", "in-frustum box should be visible");
        checkNear(minZ, 0.5f, 1e-6f, "cull_253448", "minZ starts at nearZ=0.5 when all corners > nearZ");

        // Box far outside +X plane (x in [50, 52], z in [10, 12])
        const float outCorners[8][4] = {
            {50, -1, 10, 1}, {52, -1, 10, 1}, {50, 1, 10, 1}, {52, 1, 10, 1},
            {50, -1, 12, 1}, {52, -1, 12, 1}, {50, 1, 12, 1}, {52, 1, 12, 1}};
        const uint32_t culled = msae::decomp::culling::frustumCullCorners(
            identity, planes, 0.5f, 100.0f, outCorners, 8u, nullptr, nullptr);
        check(culled == 0u, "cull_253448", "far-right box should be culled");

        // Box enclosing camera origin -> fallback sphere test keeps it visible
        const float originCorners[8][4] = {
            {-5, -5, -5, 1}, {5, -5, -5, 1}, {-5, 5, -5, 1}, {5, 5, -5, 1},
            {-5, -5, 5, 1}, {5, -5, 5, 1}, {-5, 5, 5, 1}, {5, 5, 5, 1}};
        const uint32_t enclosing = msae::decomp::culling::frustumCullCorners(
            identity, planes, 10.0f, 100.0f, originCorners, 8u, nullptr, nullptr);
        check(enclosing == 1u, "cull_253448", "camera-enclosing box must pass sphere fallback");

        // 2. OBB directional projection overlap (0x202E08)
        const float dir[4] = {0.0f, 0.0f, 1.0f, 0.0f};
        const float halfA[3] = {2.0f, 1.0f, 2.0f};
        const float halfB[3] = {1.0f, 1.0f, 1.0f};
        float matBBehind[16] = {
            1, 0, 0, 0,
            0, 1, 0, 0,
            0, 0, 1, 0,
            0, 0, -5, 1};
        float scratch[8][4] = {};
        // B is fully behind A (z < 0) and strictly inside A's X span [-2, 2] -> returns 2
        const int32_t rContained = msae::decomp::culling::testObbDirectionalOverlap(
            dir, identity, halfA, matBBehind, halfB, scratch);
        check(rContained == 2, "cull_202E08", "behind & X-contained should return 2");

        // B is fully in front of A (z > 0) -> frontCountB == 8 -> returns 0
        float matBFront[16] = {
            1, 0, 0, 0,
            0, 1, 0, 0,
            0, 0, 1, 0,
            0, 0, 5, 1};
        const int32_t rFront = msae::decomp::culling::testObbDirectionalOverlap(
            dir, identity, halfA, matBFront, halfB, scratch);
        check(rFront == 0, "cull_202E08", "fully in front should return 0");
    }

    void testBucketsModule()
    {
        // 1. GS TEX0 encoding (0x281830)
        const uint64_t tex0 = msae::decomp::buckets::encodeGsTex0(
            0x0100u, // basePage -> block 0x2000
            0x0010u, // tbpOffset -> tbp0 = 0x2010
            4u,      // tbw
            0x13u,   // PSMT8 -> sets CLD bit 61
            8u,      // tw (256)
            8u,      // th (256)
            1u,      // tcc
            0u,      // tfx
            true,
            2u,      // clutPageOff -> (0x102 << 5) = 0x2040
            4u);     // clutBlockOff -> cbp = 0x2044
        check((tex0 & 0x3FFFull) == 0x2010ull, "buckets_281830", "TBP0 bits 0..13");
        check(((tex0 >> 14) & 0x3Full) == 4ull, "buckets_281830", "TBW bits 14..19");
        check(((tex0 >> 20) & 0x3Full) == 0x13ull, "buckets_281830", "PSM bits 20..25");
        check(((tex0 >> 37) & 0x3FFFull) == 0x2044ull, "buckets_281830", "CBP bits 37..50");
        check(((tex0 >> 61) & 0x7ull) == 1ull, "buckets_281830", "PSMT8 sets CLD=1");

        // 2. VIF1 UNPACK V4_32 header (0x282168)
        const uint32_t hdr = msae::decomp::buckets::encodeVif1UnpackHeader(9u, 0x30u);
        check(hdr == 0x6C090030u, "buckets_282168", "VIF1 UNPACK V4_32 header encoding");

        // 3. Native bucket sorters (0x23E6E0, 0x23E710, 0x23E870)
        {
            uint32_t itemsMat[4] = {0x10u, 0x20u, 0x30u, 0x40u};
            const uint32_t keysMat[4] = {5u, 100u, 5u, 20u};
            msae::decomp::buckets::sortBucketMaterialDesc(itemsMat, keysMat, 4u);
            check(itemsMat[0] == 0x20u && itemsMat[1] == 0x40u &&
                  itemsMat[2] == 0x10u && itemsMat[3] == 0x30u,
                  "buckets_23E6E0", "material descending preserves tie order");

            uint32_t itemsAlpha[4] = {0xA1u, 0xA2u, 0xA3u, 0xA4u};
            const float distsAlpha[4] = {12.5f, 99.0f, 12.5f, 3.0f};
            msae::decomp::buckets::sortBucketCamDistDesc(itemsAlpha, distsAlpha, 4u);
            check(itemsAlpha[0] == 0xA2u && itemsAlpha[1] == 0xA1u &&
                  itemsAlpha[2] == 0xA3u && itemsAlpha[3] == 0xA4u,
                  "buckets_23E710", "camDist descending back-to-front");

            uint32_t itemsOpaque[4] = {0xB1u, 0xB2u, 0xB3u, 0xB4u};
            const float distsOpaque[4] = {40.0f, 5.0f, 20.0f, 5.0f};
            msae::decomp::buckets::sortBucketCamDistAsc(itemsOpaque, distsOpaque, 4u);
            check(itemsOpaque[0] == 0xB2u && itemsOpaque[1] == 0xB4u &&
                  itemsOpaque[2] == 0xB3u && itemsOpaque[3] == 0xB1u,
                  "buckets_23E870", "camDist ascending front-to-back");
        }
    }

    void testPostFxModule()
    {
        // 1. BT.601 RGBA5551 luminance
        checkNear(msae::decomp::postfx::computeBt601LuminanceRgb5551(0x0000u), 0.0f, 1e-6f,
                  "postfx_2172F8", "black pixel luminance");
        // Pure white (31, 31, 31) -> (248, 248, 248) -> 248*(0.30+0.59+0.11) = 248.0
        checkNear(msae::decomp::postfx::computeBt601LuminanceRgb5551(0x7FFFu), 248.0f, 1e-3f,
                  "postfx_2172F8", "white pixel luminance");

        // 2. Sun occlusion smoother (0x21AF80): instant rise, -16/frame decay
        check(msae::decomp::postfx::smoothSunOcclusionCount(10, 200) == 200, "postfx_21AF80", "instant rise");
        check(msae::decomp::postfx::smoothSunOcclusionCount(200, 10) == 184, "postfx_21AF80", "decay by 16");
        check(msae::decomp::postfx::smoothSunOcclusionCount(20, 10) == 10, "postfx_21AF80", "clamp decay to target");

        // 3. Full auto-exposure state update (0x2172F8) on uniform bright buffer
        std::vector<uint16_t> pixels(256u * 128u, 0x7FFFu);
        float ringBuf[2][6] = {};
        int32_t ringCount[2] = {0, 0};
        int32_t ringCursor[2] = {0, 0};
        int32_t activeVp = 0;
        float targetExp[2] = {1.0f, 1.0f};
        float smoothedExp[2] = {1.0f, 1.0f};

        msae::decomp::postfx::updateAutoExposureState(
            pixels.data(), false, ringBuf, ringCount, ringCursor, activeVp,
            targetExp, smoothedExp, 0.4f, 0.0f, 1.0f, 0.5f);
        check(ringCount[0] == 1 && ringCursor[0] == 1, "postfx_2172F8", "ring count/cursor advanced");
        check(targetExp[0] >= 0.4f && targetExp[0] < 0.5f, "postfx_2172F8", "bright scene lowers target exposure");
        check(smoothedExp[0] < 1.0f && smoothedExp[0] > targetExp[0], "postfx_2172F8", "EMA moves toward target");
    }

    void testMusicModule()
    {
        msae::decomp::music::StreamWaitBoundState tracker{};
        uint32_t state = 1u;
        for (int i = 0; i < 7; ++i)
        {
            const uint32_t waiting = msae::decomp::music::checkPrebufferingBounded(0x100000u, state, tracker);
            check(waiting == 1u && state == 1u, "music_241EA8", "polls 1..7 keep state==1");
        }
        const uint32_t eighth = msae::decomp::music::checkPrebufferingBounded(0x100000u, state, tracker);
        check(eighth == 0u && state == 2u, "music_241EA8", "8th poll promotes stalled state 1->2");

        check(msae::decomp::music::nextStateOnSwitchRequest(0) == 2u, "music_12FDB8", "active>=0 stops first");
        check(msae::decomp::music::nextStateOnSwitchRequest(-1) == 4u, "music_12FDB8", "active<0 opens directly");
    }

    void testAudio3DModule()
    {
        msae::decomp::audio3d::Listener3D listener{};
        listener.rightVec[0] = 1.0f;
        listener.rightVec[1] = 0.0f;
        listener.rightVec[2] = 0.0f;
        listener.pos[0] = 0.0f;
        listener.pos[1] = 0.0f;
        listener.pos[2] = 0.0f;
        listener.vel[0] = 0.0f;
        listener.vel[1] = 0.0f;
        listener.vel[2] = 0.0f;
        listener.masterGain = 1.0f;

        msae::decomp::audio3d::Emitter3D emitter{};
        emitter.pos[0] = 10.0f; // Straight to listener's RIGHT
        emitter.pos[1] = 0.0f;
        emitter.pos[2] = 0.0f;
        emitter.vel[0] = -10.0f; // Approaching listener
        emitter.vel[1] = 0.0f;
        emitter.vel[2] = 0.0f;
        emitter.dir[0] = -1.0f;
        emitter.dir[1] = 0.0f;
        emitter.dir[2] = 0.0f;
        emitter.baseGain = 1.0f;
        emitter.maxDist = 100.0f;
        emitter.rolloffExp = 1.0f;
        emitter.refDist = 10.0f;
        emitter.fadeStartDist = 80.0f;
        emitter.cutoffDist = 100.0f;
        emitter.minGain = 0.0f;
        emitter.maxGain = 1.0f;
        emitter.outerConeGain = 1.0f;
        emitter.innerConeAngle = 0.0f;
        emitter.outerConeAngle = 0.0f;
        emitter.dopplerFactor = 1.0f;
        emitter.scaleDistFlag = 0u;

        msae::decomp::audio3d::SolverOut3D out{};
        out.dopplerCur = 1.0f;
        out.dopplerPrev = 1.0f;
        out.dopplerRaw = 1.0f;

        msae::decomp::audio3d::solve3dEmitter(listener, emitter, out);
        // Straight right -> azimuth=0 -> L=sin(0)=0, R=cos(0)=1
        checkNear(out.leftGain, 0.0f, 1e-4f, "audio3d_242730", "straight-right leftGain ~ 0");
        checkNear(out.rightGain, 1.0f, 1e-4f, "audio3d_242730", "straight-right rightGain ~ 1");
        // Approaching emitter -> Doppler raw = 343.3 / (343.3 - (-10))? Wait: dirUnit=(+1,0,0), vEmitter=-10 => 343.3 / 353.3?
        // Wait: (343.3 - 0) / (343.3 - 1*(-10)) = 343.3 / 353.3; let's verify exact formula!
        const float expectedRaw = 343.3f / (343.3f - (-10.0f));
        checkNear(out.dopplerRaw, expectedRaw, 1e-5f, "audio3d_242730", "exact Doppler raw");
        checkNear(out.dopplerCur, 0.5f * (1.0f + expectedRaw), 1e-5f, "audio3d_242730", "2-frame Doppler average");

        // Straight ahead -> equal-power pan L == R == ~0.7071
        emitter.pos[0] = 0.0f;
        emitter.pos[2] = 10.0f;
        msae::decomp::audio3d::solve3dEmitter(listener, emitter, out);
        checkNear(out.leftGain, 0.70710678f, 1e-3f, "audio3d_242730", "center pan L ~ 0.7071");
        checkNear(out.rightGain, 0.70710678f, 1e-3f, "audio3d_242730", "center pan R ~ 0.7071");
    }

    void testVoiceAndReverbModules()
    {
        // Voice comparator (0x23FCF8)
        check(msae::decomp::voices::compareVoiceBankIds(-1, -1) == 0, "voice_23FCF8", "both -1 -> 0");
        check(msae::decomp::voices::compareVoiceBankIds(-1, 5) == 1, "voice_23FCF8", "-1 vs active -> 1");
        check(msae::decomp::voices::compareVoiceBankIds(5, -1) == -1, "voice_23FCF8", "active vs -1 -> -1");
        check(msae::decomp::voices::compareVoiceBankIds(3, 7) == 0, "voice_23FCF8", "both active -> 0");

        // Voice volume scaling
        check(msae::decomp::voices::computeScaledVoiceVol(0.5f, 0.5f, 0x4000u, 1.0f) == 0x1000u,
              "voice_240528", "volume scaling");

        // Reverb zone detector (0x132B48) & SPU2 presets (0x240C18)
        check(msae::decomp::reverb::detectReverbZoneFromWheelFlags(0x00u, 0x00u) == 0u, "reverb_132B48", "open snow");
        check(msae::decomp::reverb::detectReverbZoneFromWheelFlags(0x40u, 0x00u) == 1u, "reverb_132B48", "front bit 6 -> tunnel");
        check(msae::decomp::reverb::detectReverbZoneFromWheelFlags(0x00u, 0x40u) == 1u, "reverb_132B48", "rear bit 6 -> tunnel");
        check(msae::decomp::reverb::isSpecialAudioSurface(4), "reverb_132B48", "surface 4");
        check(msae::decomp::reverb::isSpecialAudioSurface(9), "reverb_132B48", "surface 9");
        check(!msae::decomp::reverb::isSpecialAudioSurface(2), "reverb_132B48", "surface 2 not special");

        const auto p0 = msae::decomp::reverb::selectReverbPreset(0u);
        const auto p1 = msae::decomp::reverb::selectReverbPreset(1u);
        check(p0.valid && p0.spu2Mode == 5u && p0.depthL == 0x666u && p0.depthR == 0x666u,
              "reverb_240C18", "zone 0 preset mode=5 depth=0x666");
        check(p1.valid && p1.spu2Mode == 1u && p1.depthL == 0xCCCu && p1.depthR == 0xCCCu,
              "reverb_240C18", "zone 1 preset mode=1 depth=0xCCC");
    }

    void testGraphicsEnhancements()
    {
        // 1. parseAspectRatio
        checkNear(msae::decomp::parseAspectRatio("21:9", 0.0f), 21.0f / 9.0f, 1e-5f, "enh_aspect", "21:9 parsed");
        checkNear(msae::decomp::parseAspectRatio("32:9", 0.0f), 32.0f / 9.0f, 1e-5f, "enh_aspect", "32:9 parsed");
        checkNear(msae::decomp::parseAspectRatio("16:9", 0.0f), 16.0f / 9.0f, 1e-5f, "enh_aspect", "16:9 parsed");
        checkNear(msae::decomp::parseAspectRatio("4:3", 0.0f), 4.0f / 3.0f, 1e-5f, "enh_aspect", "4:3 parsed");
        checkNear(msae::decomp::parseAspectRatio("2.39", 0.0f), 2.39f, 1e-5f, "enh_aspect", "float aspect parsed");
        checkNear(msae::decomp::parseAspectRatio("bad", 1.5f), 1.5f, 1e-5f, "enh_aspect", "invalid returns default");

        // 2. applyCameraEnhancements: 1:1 stock identity
        {
            float fovY = 1.0f;
            float aspect = 16.0f / 9.0f;
            float farZ = 1000.0f;
            msae::decomp::camera::applyCameraEnhancements(fovY, aspect, farZ, 1.0f, 0.0f, 0.0f, 1.0f);
            checkNear(fovY, 1.0f, 1e-6f, "enh_cam_stock", "fovY unchanged");
            checkNear(aspect, 16.0f / 9.0f, 1e-6f, "enh_cam_stock", "aspect unchanged");
            checkNear(farZ, 1000.0f, 1e-6f, "enh_cam_stock", "farZ unchanged");
        }

        // 3. applyCameraEnhancements: ultrawide + fovScale + drawDistScale + splitscreen
        {
            float fovY = 1.0f;
            float aspect = 16.0f / 9.0f;
            float farZ = 1000.0f;
            const float wide = 21.0f / 9.0f;
            msae::decomp::camera::applyCameraEnhancements(fovY, aspect, farZ, 1.15f, 0.0f, wide, 1.5f);
            checkNear(fovY, 1.15f, 1e-6f, "enh_cam_wide", "fovY scaled by 1.15");
            checkNear(aspect, wide, 1e-5f, "enh_cam_wide", "fullscreen maps to 21:9");
            checkNear(farZ, 1500.0f, 1e-5f, "enh_cam_wide", "farZ scaled by 1.5");

            float splitAspect = (16.0f / 9.0f) * 0.5f;
            msae::decomp::camera::applyCameraEnhancements(fovY, splitAspect, farZ, 1.0f, 75.0f, wide, 1.0f);
            checkNear(fovY, 75.0f * (3.14159265358979323846f / 180.0f), 1e-5f, "enh_cam_deg", "fovDeg overrides");
            checkNear(splitAspect, wide * 0.5f, 1e-5f, "enh_cam_split", "vertical split preserves half aspect");

            float squareAspect = 1.0f;
            msae::decomp::camera::applyCameraEnhancements(fovY, squareAspect, farZ, 1.0f, 0.0f, wide, 1.0f);
            checkNear(squareAspect, 1.0f, 1e-6f, "enh_cam_square", "utility 1.0 aspect untouched");
        }

        // 4. applyDrawDistanceScale
        checkNear(msae::decomp::culling::applyDrawDistanceScale(1000.0f, 1.0f), 1000.0f, 1e-6f, "enh_draw_stock", "1.0x identity");
        checkNear(msae::decomp::culling::applyDrawDistanceScale(1000.0f, 2.0f), 2000.0f, 1e-5f, "enh_draw_ext", "2.0x scaled");

        // 5. computeExposureFixValue & scaleSunBloomVisibility
        check(msae::decomp::postfx::computeExposureFixValue(1.0f, 1.0f, 1.0f) == 128u, "enh_exp_stock", "1.0 bias -> 128");
        check(msae::decomp::postfx::computeExposureFixValue(1.0f, 1.0f, 0.95f) == 121u, "enh_exp_enh", "0.95 bias -> 121");
        check(msae::decomp::postfx::computeExposureFixValue(2.0f, 2.0f, 2.0f) == 510u, "enh_exp_clamp", "clamped at 510");
        check(msae::decomp::postfx::scaleSunBloomVisibility(200, 1.0f) == 200, "enh_bloom_stock", "1.0x identity");
        check(msae::decomp::postfx::scaleSunBloomVisibility(200, 0.95f) == 190, "enh_bloom_enh", "0.95x scaled");
        check(msae::decomp::postfx::scaleSunBloomVisibility(200, 0.0f) == 0, "enh_bloom_zero", "0.0x disabled");
        check(msae::decomp::postfx::shouldSubmitSpeedBlurPass(0.5f, true), "enh_blur_on", "positive strength + enabled submits");
        check(!msae::decomp::postfx::shouldSubmitSpeedBlurPass(0.5f, false), "enh_blur_off", "disabled skips blur");
        check(!msae::decomp::postfx::shouldSubmitSpeedBlurPass(0.0f, true), "enh_blur_zero", "zero strength skips blur");
        check(!msae::decomp::postfx::shouldSubmitSpeedBlurPass(-0.1f, true), "enh_blur_neg", "negative strength skips blur");
    }

    void testCollisionModule()
    {
        using namespace msae::decomp::collision;

        // 1. 0x2628F8: 5-plane Cyrus-Beck segment clipper
        {
            // Trivial outside reject on plane 2 (both > 0)
            const float dA[5] = {-0.05f, -0.05f, 1.0f, -1.0f, -1.0f};
            const float dB[5] = {-0.05f, -0.05f, 2.0f, -1.0f, -1.0f};
            float tNum[2] = {9.0f, 9.0f};
            float tDen[2] = {9.0f, 9.0f};
            uint32_t hit[2] = {99u, 99u};
            clipSegment5Planes(dA, dB, tNum, tDen, hit);
            check(hit[0] == 0u && hit[1] == 0u, "collision_2628F8", "outside pair trivially rejected");
        }
        {
            // Vertex A strictly inside all 5 planes, vertex B exits across bevel plane 3
            const float dA[5] = {-0.04f, -0.06f, -1.0f, -0.5f, -1.0f};
            const float dB[5] = {-0.04f, -0.06f, -1.0f,  1.5f, -1.0f};
            float tNum[2] = {};
            float tDen[2] = {};
            uint32_t hit[2] = {};
            clipSegment5Planes(dA, dB, tNum, tDen, hit);
            check(hit[0] == 6u, "collision_2628F8", "inside endpoint A flags hit0=6");
            check(hit[1] == 3u, "collision_2628F8", "exit across plane 3 flags hit1=3");
            checkNear(tNum[1] / tDen[1], 0.75f, 1e-6f, "collision_2628F8", "exit ratio from B is 1.5 / 2.0 = 0.75");
        }
        {
            // Crossing entry plane 2 at t0=0.75 and exit plane 4 at t1=0.75 -> t0+t1=1.5 > 1 -> empty reject
            const float dA[5] = {-0.04f, -0.06f,  3.0f, -1.0f, -1.0f};
            const float dB[5] = {-0.04f, -0.06f, -1.0f, -1.0f,  3.0f};
            float tNum[2] = {};
            float tDen[2] = {};
            uint32_t hit[2] = {};
            clipSegment5Planes(dA, dB, tNum, tDen, hit);
            check(hit[0] == 0u && hit[1] == 0u, "collision_2628F8", "disjoint clipped interval rejected");
        }

        // Helper to construct a unit-normal MeshTriangle
        auto makeTri = [](const float v0[3], const float v1[3], const float v2[3]) -> MeshTriangle
        {
            MeshTriangle t{};
            for (int i = 0; i < 3; ++i)
            {
                t.v[0][i] = v0[i];
                t.v[1][i] = v1[i];
                t.v[2][i] = v2[i];
            }
            const float e1[3] = {v1[0] - v0[0], v1[1] - v0[1], v1[2] - v0[2]};
            const float e2[3] = {v2[0] - v0[0], v2[1] - v0[1], v2[2] - v0[2]};
            float nx = e1[1] * e2[2] - e1[2] * e2[1];
            float ny = e1[2] * e2[0] - e1[0] * e2[2];
            float nz = e1[0] * e2[1] - e1[1] * e2[0];
            const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
            if (len > 0.0f)
            {
                nx /= len;
                ny /= len;
                nz /= len;
            }
            t.plane[0] = nx;
            t.plane[1] = ny;
            t.plane[2] = nz;
            t.plane[3] = nx * v0[0] + ny * v0[1] + nz * v0[2];
            return t;
        };

        // Unit box centered at origin in poly space (half extents 1, 0.5, 1)
        const float boxVerts[8][4] = {
            {-1.0f, -0.5f, -1.0f, 1.0f}, {1.0f, -0.5f, -1.0f, 1.0f},
            {-1.0f,  0.5f, -1.0f, 1.0f}, {1.0f,  0.5f, -1.0f, 1.0f},
            {-1.0f, -0.5f,  1.0f, 1.0f}, {1.0f, -0.5f,  1.0f, 1.0f},
            {-1.0f,  0.5f,  1.0f, 1.0f}, {1.0f,  0.5f,  1.0f, 1.0f},
        };
        const uint32_t adjData[8][3] = {
            {1, 2, 4}, {0, 3, 5}, {0, 3, 6}, {1, 2, 7},
            {0, 5, 6}, {1, 4, 7}, {2, 4, 7}, {3, 5, 6},
        };
        PolyAdjList boxAdj[8];
        for (int i = 0; i < 8; ++i)
        {
            boxAdj[i].count = 3u;
            boxAdj[i].neighbors = adjData[i];
        }

        const float identity[16] = {
            1, 0, 0, 0,
            0, 1, 0, 0,
            0, 0, 1, 0,
            0, 0, 0, 1};
        const float translateWorld[16] = {
            1, 0, 0, 0,
            0, 1, 0, 0,
            0, 0, 1, 0,
            10, 20, 30, 1};

        // 2. Single floor triangle at y = -0.45 (normal +Y, d = -0.45 < 0 -> front-facing toward box center)
        //    Bottom box vertices at y = -0.50 penetrate by -0.05 (inside slabThickness 0.10).
        {
            const float v0[3] = {-3.0f, -0.45f, -3.0f};
            const float v1[3] = {-3.0f, -0.45f,  3.0f};
            const float v2[3] = { 3.0f, -0.45f,  0.0f};
            const MeshTriangle floorTri = makeTri(v0, v1, v2);
            ContactPoint raw[20]{};
            ContactPoint fin[20]{};
            uint32_t rawCount = 99u;
            uint32_t finalCount = 99u;
            evalMeshPolyCollision(&floorTri, 1u, boxVerts, 8u, boxAdj,
                                  identity, translateWorld, 0.1f,
                                  raw, &rawCount, fin, &finalCount, 20u);
            check(rawCount > 0u, "collision_264B30_floor", "floor contact emits raw candidates");
            check(finalCount == 1u, "collision_264B30_floor", "single floor triangle emits 1 best face contact");
            checkNear(fin[0].normal[0], 0.0f, 1e-5f, "collision_264B30_floor", "normal.x == 0");
            checkNear(fin[0].normal[1], 1.0f, 1e-5f, "collision_264B30_floor", "normal.y == 1");
            checkNear(fin[0].normal[2], 0.0f, 1e-5f, "collision_264B30_floor", "normal.z == 0");
            checkNear(fin[0].normal[3], -0.049f, 1e-4f, "collision_264B30_floor", "depth == -0.05 + 0.001");
            checkNear(fin[0].pos[1], 19.5f, 1e-4f, "collision_264B30_floor", "world pos.y == 20 - 0.5");
            check(fin[0].triIndex == 0u && fin[0].flags == 0u, "collision_264B30_floor", "triIndex=0, flags=0");
        }

        // 3. Shared-edge two-triangle angled ridge -> verifies Voronoi bevel smoothing
        {
            const float a0[3] = { 0.0f, -0.44f, -2.0f};
            const float a1[3] = { 0.0f, -0.44f,  2.0f};
            const float a2[3] = { 2.0f, -0.64f,  0.0f};
            const float b0[3] = { 0.0f, -0.44f,  2.0f};
            const float b1[3] = { 0.0f, -0.44f, -2.0f};
            const float b2[3] = {-2.0f, -0.64f,  0.0f};
            const MeshTriangle ridge[2] = {makeTri(a0, a1, a2), makeTri(b0, b1, b2)};
            ContactPoint raw[20]{};
            ContactPoint fin[20]{};
            uint32_t rawCount = 0u;
            uint32_t finalCount = 0u;
            evalMeshPolyCollision(ridge, 2u, boxVerts, 8u, boxAdj,
                                  identity, identity, 0.1f,
                                  raw, &rawCount, fin, &finalCount, 20u);
            check(finalCount >= 2u, "collision_264B30_shared", "shared ridge produces contacts");
            // Check that at least one contact received the averaged vertical edge normal (0, 1, 0)
            bool sawAveragedNormal = false;
            for (uint32_t i = 0u; i < finalCount; ++i)
            {
                if (std::fabs(fin[i].normal[0]) < 1e-4f &&
                    std::fabs(fin[i].normal[1] - 1.0f) < 1e-4f &&
                    std::fabs(fin[i].normal[2]) < 1e-4f)
                {
                    sawAveragedNormal = true;
                }
            }
            check(sawAveragedNormal, "collision_264B30_shared", "shared edge averages adjacent normals to +Y");
        }

        // 4. Back-facing plane (d > 0 in poly space) must be rejected from finalContacts
        {
            const float v0[3] = {-3.0f, 0.45f, -3.0f};
            const float v1[3] = {-3.0f, 0.45f,  3.0f};
            const float v2[3] = { 3.0f, 0.45f,  0.0f};
            const MeshTriangle backTri = makeTri(v0, v1, v2); // normal +Y, d = +0.45 >= 0
            ContactPoint raw[20]{};
            ContactPoint fin[20]{};
            uint32_t rawCount = 0u;
            uint32_t finalCount = 99u;
            evalMeshPolyCollision(&backTri, 1u, boxVerts, 8u, boxAdj,
                                  identity, identity, 0.1f,
                                  raw, &rawCount, fin, &finalCount, 20u);
            check(finalCount == 0u, "collision_264B30_backface", "plane with d >= 0 rejected from finalContacts");
        }

        // 5. > 64 active triangles cap & maxContacts cap (memory safety under ASan)
        {
            std::vector<MeshTriangle> many(80u);
            for (uint32_t k = 0u; k < 80u; ++k)
            {
                const float y = -0.48f + 0.0005f * static_cast<float>(k);
                const float v0[3] = {-3.0f, y, -3.0f};
                const float v1[3] = {-3.0f, y,  3.0f};
                const float v2[3] = { 3.0f, y,  0.0f};
                many[k] = makeTri(v0, v1, v2);
            }
            ContactPoint raw[4]{};
            ContactPoint fin[4]{};
            uint32_t rawCount = 0u;
            uint32_t finalCount = 0u;
            evalMeshPolyCollision(many.data(), static_cast<uint32_t>(many.size()),
                                  boxVerts, 8u, boxAdj,
                                  identity, identity, 0.1f,
                                  raw, &rawCount, fin, &finalCount, 4u);
            check(rawCount <= 4u && finalCount <= 4u && finalCount > 0u,
                  "collision_264B30_caps", "respects 64-tri and maxContacts=4 caps without overflow");
        }
    }
} // namespace

int main()
{
    testCameraModule();
    testCullingModule();
    testCollisionModule();
    testBucketsModule();
    testPostFxModule();
    testMusicModule();
    testAudio3DModule();
    testVoiceAndReverbModules();
    testGraphicsEnhancements();

    if (g_failures == 0)
    {
        std::printf("[PASS] all msae decomp unit tests passed (0 failures)\n");
        return 0;
    }
    std::fprintf(stderr, "[FAIL] msae decomp unit tests had %d failure(s)\n", g_failures);
    return 1;
}
