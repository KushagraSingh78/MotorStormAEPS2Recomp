// Standalone clean-room host unit tests for all 8 decompiled Graphics & Audio
// EE pipeline modules (msae_camera, msae_culling, msae_render_buckets,
// msae_postfx, msae_music_stream, msae_audio_3d, msae_voice_mixer, msae_reverb).

#include "msae_audio_3d.h"
#include "msae_camera.h"
#include "msae_camera_ctrl.h"
#include "msae_collision.h"
#include "msae_culling.h"
#include "msae_decomp_common.h"
#include "msae_frame_pacing.h"
#include "msae_lighting.h"
#include "msae_music_stream.h"
#include "msae_postfx.h"
#include "msae_render_buckets.h"
#include "msae_reverb.h"
#include "msae_shadows.h"
#include "msae_sound_bank.h"
#include "msae_vehicle_skin.h"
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

        // Regression test for 0x281830 TEX0 override mask sign-extension:
        // must clear ONLY TFX bits [36:35] and set them to 3, preserving CBP/CLD bits [63:37].
        {
            const uint64_t noOverride = msae::decomp::buckets::applyGsTex0Override(tex0, 0ull);
            check(noOverride == tex0, "buckets_281830_override", "inactive state leaves TEX0 untouched");

            const uint64_t overrideActive = 0x8100ull << 42;
            const uint64_t overridden = msae::decomp::buckets::applyGsTex0Override(tex0, overrideActive);
            check(((overridden >> 35) & 0x3ull) == 3ull, "buckets_281830_override", "TFX bits [36:35] forced to 3");
            check(((overridden >> 37) & 0x3FFFull) == 0x2044ull, "buckets_281830_override", "CBP bits [50:37] preserved");
            check(((overridden >> 61) & 0x7ull) == 1ull, "buckets_281830_override", "CLD bit 61 preserved");
            check((overridden & 0x7FFFFFFFFull) == (tex0 & 0x7FFFFFFFFull),
                  "buckets_281830_override", "lower 35 bits preserved");
        }

        // 2. VIF1 UNPACK V4_32 header (0x282168)
        const uint32_t hdr = msae::decomp::buckets::encodeVif1UnpackHeader(9u, 0x30u);
        check(hdr == 0x6C090030u, "buckets_282168", "VIF1 UNPACK V4_32 header encoding");

        // 3. Native bucket sorters (0x23E6E0, 0x23E710, 0x23E870) + NaN strict-weak-ordering safety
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

            const float qnan = std::nanf("");
            uint32_t itemsNanDesc[5] = {1u, 2u, 3u, 4u, 5u};
            const float distsNanDesc[5] = {qnan, 10.0f, qnan, 50.0f, 2.0f};
            msae::decomp::buckets::sortBucketCamDistDesc(itemsNanDesc, distsNanDesc, 5u);
            check(itemsNanDesc[0] == 4u && itemsNanDesc[1] == 2u && itemsNanDesc[2] == 5u &&
                  itemsNanDesc[3] == 1u && itemsNanDesc[4] == 3u,
                  "buckets_nan_desc", "finite keys sorted before NaNs preserving NaN tie order");

            uint32_t itemsNanAsc[5] = {1u, 2u, 3u, 4u, 5u};
            const float distsNanAsc[5] = {qnan, 10.0f, qnan, 50.0f, 2.0f};
            msae::decomp::buckets::sortBucketCamDistAsc(itemsNanAsc, distsNanAsc, 5u);
            check(itemsNanAsc[0] == 5u && itemsNanAsc[1] == 2u && itemsNanAsc[2] == 4u &&
                  itemsNanAsc[3] == 1u && itemsNanAsc[4] == 3u,
                  "buckets_nan_asc", "finite keys sorted asc before NaNs preserving NaN tie order");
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

        // Switching to a different stream object resets pollCount to 1.
        uint32_t stateB = 1u;
        check(msae::decomp::music::checkPrebufferingBounded(0x100020u, stateB, tracker) == 1u,
              "music_241EA8", "new stream object starts fresh poll count");
        check(tracker.pollCount == 1u, "music_241EA8", "tracker pollCount reset to 1 on new obj");

        // Non-1 state clears pollCount and returns 0.
        uint32_t stateIdle = 3u;
        check(msae::decomp::music::checkPrebufferingBounded(0x100020u, stateIdle, tracker) == 0u &&
              tracker.pollCount == 0u,
              "music_241EA8", "state!=1 clears pollCount and returns 0");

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

    // =========================================================================
    // End-to-end PS2Runtime + EeScheduler regression tests for BUCKETS, VOICES,
    // and MUSIC hooks (post-IOP stall fixes, stack-frame safety, checkpointDue,
    // blocking WaitSema via EeDispatcherTransfer, and cross-thread nesting).
    // =========================================================================
    namespace hook_test
    {
        void setEnvVar(const char *name, const char *value)
        {
#ifdef _WIN32
            _putenv_s(name, value);
#else
            setenv(name, value, 1);
#endif
        }

        void unsetEnvVar(const char *name)
        {
#ifdef _WIN32
            _putenv_s(name, "");
#else
            unsetenv(name);
#endif
        }

        void stubNoOp(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            ctx->pc = getRegU32(ctx, 31);
        }

        void stubRetZero(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            setReturnU32(ctx, 0u);
            ctx->pc = getRegU32(ctx, 31);
        }

        void stubRetOne(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            setReturnU32(ctx, 1u);
            ctx->pc = getRegU32(ctx, 31);
        }

        // --- BUCKETS 0x23E988 checkpointDue & cross-thread fallback state ---
        uint32_t g_bucket23EB88Calls = 0u;
        uint32_t g_bucketOrig23E988Calls = 0u;
        uint32_t g_bucketCheckpointsTriggered = 0u;
        bool g_bucketMainCompleted = false;

        void stubOrig23E988(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            ++g_bucketOrig23E988Calls;
            ctx->pc = getRegU32(ctx, 31);
        }

        void stub23EB88Checkpoint(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
        {
            // Simulate a lifted callee whose backward edge triggers eeCheckpointDue()
            // repeatedly; old callGuestFunction spun forever once checkpointDue() fired.
            if (runtime->eeScheduler().checkpointDue(0x00400000u))
            {
                ++g_bucketCheckpointsTriggered;
                // Re-execute this PC on resume (matches generated backward-edge return).
                return;
            }
            ++g_bucket23EB88Calls;
            ctx->pc = getRegU32(ctx, 31);
        }

        void entryRunBucket23E988(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            R5900Context sub = *ctx;
            msae::decomp::setRegU32(&sub, 4, 0x00180000u); // bucket addr
            msae::decomp::callGuestAddress(0x23E988u, rdram, &sub, runtime);
            g_bucketMainCompleted = true;
            ctx->pc = 0u;
            runtime->eeScheduler().requestStop();
        }

        // --- BUCKETS 0x289E88 / 0x289FF0 state ---
        uint32_t g_vramFlushCalls = 0u;
        uint32_t g_vramDmaCommits = 0u;
        uint32_t g_vramDmaLastBytes = 0u;

        void stub28A288Flush(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
        {
            ++g_vramFlushCalls;
            const uint32_t ring = getRegU32(ctx, 4);
            // Bump epoch and reset cursor to base (matches guest ring wrap flush).
            const uint16_t epoch = static_cast<uint16_t>(msae::decomp::readU16(rdram, ring + 0x20u) + 1u);
            msae::decomp::writeU16(rdram, ring + 0x20u, epoch);
            const uint32_t base0 = msae::decomp::readU32(rdram, ring + 0x04u);
            msae::decomp::writeU32(rdram, ring + 0x0Cu, base0);
            ctx->pc = getRegU32(ctx, 31);
        }

        void stub2BAAD0Commit(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            ++g_vramDmaCommits;
            g_vramDmaLastBytes = getRegU32(ctx, 6);
            setReturnU32(ctx, 1u);
            ctx->pc = getRegU32(ctx, 31);
        }

        // --- VOICES 0x240528 stack-clobber & blocking semaphore state ---
        uint32_t g_voiceAllocatedVoiceAddr = 0u;
        uint32_t g_voiceAllocatedChanCalls = 0u;
        uint32_t g_voiceFlushCacheCalls = 0u;
        int g_voiceWaitSemaId = -1;
        uint32_t g_voice256F70Calls = 0u;
        bool g_voiceMainCompleted = false;

        void stub2423F8ScribbleStack(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
        {
            // Simulate a normal MIPS callee allocating a 256-byte frame below $sp
            // and filling it with 0xDEADBEEF. Under the old 0x240528 bug where
            // pendingQueueAddr = savedSp - 0x100 while callees received $sp == savedSp,
            // this clobbered pendingQueueAddr[0..63]!
            const uint32_t sp = getRegU32(ctx, 29);
            for (uint32_t off = 4u; off <= 0x100u; off += 4u)
            {
                msae::decomp::writeU32(rdram, sp - off, 0xDEADBEEFu);
            }
            ctx->pc = getRegU32(ctx, 31);
        }

        void stub256DD8AllocChan(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            ++g_voiceAllocatedChanCalls;
            setReturnS32(ctx, 7);
            ctx->pc = getRegU32(ctx, 31);
        }

        void stub255A78KeyOn(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            // Capture bankEntry+0x20 arg to verify valid bankEntry reached 0x242078.
            g_voiceAllocatedVoiceAddr = getRegU32(ctx, 4);
            ctx->pc = getRegU32(ctx, 31);
        }

        void stub2A2620FlushCache(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            ++g_voiceFlushCacheCalls;
            ctx->pc = getRegU32(ctx, 31);
        }

        void stub256F70WaitSema(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
        {
            ++g_voice256F70Calls;
            if (g_voiceWaitSemaId >= 0)
            {
                const int sema = g_voiceWaitSemaId;
                g_voiceWaitSemaId = -1;
                // Set PC to return address before blocking so wakeup resumes at caller return.
                ctx->pc = getRegU32(ctx, 31);
                runtime->eeScheduler().waitSemaphore(sema);
                return;
            }
            ctx->pc = getRegU32(ctx, 31);
        }

        int g_peerSemaToSignal = -1;
        bool g_peerSignaled = false;
        bool g_peerCalled23E988 = false;

        void peerSignalThreadEntry(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (g_peerCalled23E988)
            {
                // Exercise cross-thread nesting guard while main thread is blocked inside a hook.
                R5900Context sub = *ctx;
                msae::decomp::setRegU32(&sub, 4, 0x00180000u);
                msae::decomp::callGuestAddress(0x23E988u, rdram, &sub, runtime);
            }
            if (g_peerSemaToSignal >= 0)
            {
                const int sema = g_peerSemaToSignal;
                g_peerSemaToSignal = -1;
                g_peerSignaled = true;
                runtime->eeScheduler().signalSemaphore(sema, false);
                runtime->eeScheduler().transferIfRequested(false);
            }
            runtime->eeScheduler().exitCurrent(false);
        }

        void entryRunVoices240528(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            R5900Context sub = *ctx;
            msae::decomp::callGuestAddress(0x240528u, rdram, &sub, runtime);
            g_voiceMainCompleted = true;
            ctx->pc = 0u;
            runtime->eeScheduler().requestStop();
        }

        // --- MUSIC 0x241778 cooperative poll & 0x1083F0 WaitSema state ---
        uint32_t g_music2583D8Polls = 0u;
        uint32_t g_music258450Calls = 0u;
        bool g_music241778Completed = false;
        bool g_musicPeerRan = false;
        uint32_t g_music1083F0Entries = 0u;
        bool g_music1083F0Completed = false;
        int g_musicLoaderSemaId = -1;

        void stub2583D8ReadFlag(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
        {
            ++g_music2583D8Polls;
            setReturnU32(ctx, msae::decomp::readU32(rdram, 0x336080u));
            ctx->pc = getRegU32(ctx, 31);
        }

        void stub258450EndWait(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            ++g_music258450Calls;
            ctx->pc = getRegU32(ctx, 31);
        }

        void peerSetMusicTickEntry(uint8_t *rdram, R5900Context *, PS2Runtime *runtime)
        {
            g_musicPeerRan = true;
            msae::decomp::writeU32(rdram, 0x336080u, 1u);
            runtime->eeScheduler().exitCurrent(false);
        }

        void entryRunMusic241778(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            R5900Context sub = *ctx;
            msae::decomp::setRegU32(&sub, 4, 0x00190000u); // streamObj
            msae::decomp::callGuestAddress(0x241778u, rdram, &sub, runtime);
            g_music241778Completed = true;
            ctx->pc = 0u;
            runtime->eeScheduler().requestStop();
        }

        void stub1127C8BlockingLoader(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
        {
            ++g_music1083F0Entries;
            if (g_musicLoaderSemaId >= 0)
            {
                const int sema = g_musicLoaderSemaId;
                g_musicLoaderSemaId = -1;
                setReturnU32(ctx, 0x001A0000u);
                ctx->pc = getRegU32(ctx, 31);
                runtime->eeScheduler().waitSemaphore(sema);
                return;
            }
            setReturnU32(ctx, 0x001A0000u);
            ctx->pc = getRegU32(ctx, 31);
        }

        void entryRunMusic1083F0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            R5900Context sub = *ctx;
            msae::decomp::callGuestAddress(0x1083F0u, rdram, &sub, runtime);
            g_music1083F0Completed = true;
            ctx->pc = 0u;
            runtime->eeScheduler().requestStop();
        }
    } // namespace hook_test

    void testRuntimeHooksAndScheduler()
    {
        // 1. Sub-toggle helper verification before enabling MSAE_DECOMP_ALL.
        hook_test::unsetEnvVar("MSAE_DECOMP_BUCKETS_VRAM");
        check(!msae::decomp::subToggleEnabled("MSAE_DECOMP_BUCKETS_VRAM", false),
              "sub_toggle", "disabled parent always returns false");
        check(msae::decomp::subToggleEnabled("MSAE_DECOMP_BUCKETS_VRAM", true),
              "sub_toggle", "enabled parent + unset env defaults true");
        hook_test::setEnvVar("MSAE_DECOMP_BUCKETS_VRAM", "0");
        check(!msae::decomp::subToggleEnabled("MSAE_DECOMP_BUCKETS_VRAM", true),
              "sub_toggle", "explicit 0 overrides enabled parent");
        hook_test::setEnvVar("MSAE_DECOMP_BUCKETS_VRAM", "1");
        check(msae::decomp::subToggleEnabled("MSAE_DECOMP_BUCKETS_VRAM", true),
              "sub_toggle", "explicit 1 keeps sub-group enabled");
        hook_test::unsetEnvVar("MSAE_DECOMP_BUCKETS_VRAM");

        // Enable all decomp modules for hook installation tests.
        hook_test::setEnvVar("MSAE_DECOMP_ALL", "1");

        std::vector<uint8_t> rdram(32u * 1024u * 1024u, 0u);
        PS2Runtime runtime;

        // Register dummy originals at all hooked addresses + required guest callees.
        const uint32_t origAddrs[] = {
            0x23E6E0u, 0x23E710u, 0x23E870u, 0x23E988u,
            0x281830u, 0x282168u, 0x289E88u, 0x289FF0u,
            0x23FCF8u, 0x240528u, 0x242078u,
            0x12FDB8u, 0x241778u, 0x241848u, 0x241EA8u, 0x1083F0u,
        };
        for (uint32_t addr : origAddrs)
        {
            runtime.registerFunction(addr, (addr == 0x23E988u) ? hook_test::stubOrig23E988 : hook_test::stubNoOp);
        }

        // Register guest callees used by BUCKETS, VOICES, and MUSIC hooks.
        runtime.registerFunction(0x24DA18u, hook_test::stubNoOp);
        runtime.registerFunction(0x2817E8u, hook_test::stubNoOp);
        runtime.registerFunction(0x24E2F8u, hook_test::stubNoOp);
        runtime.registerFunction(0x24E760u, hook_test::stubNoOp);
        runtime.registerFunction(0x23EB88u, hook_test::stub23EB88Checkpoint);
        runtime.registerFunction(0x28A288u, hook_test::stub28A288Flush);
        runtime.registerFunction(0x2BAAD0u, hook_test::stub2BAAD0Commit);
        runtime.registerFunction(0x2A4AE0u, hook_test::stubNoOp);
        runtime.registerFunction(0x2987C8u, hook_test::stubNoOp);

        runtime.registerFunction(0x242730u, hook_test::stubNoOp);
        runtime.registerFunction(0x256EE0u, hook_test::stubRetOne);
        runtime.registerFunction(0x2423F8u, hook_test::stub2423F8ScribbleStack);
        runtime.registerFunction(0x226EC0u, hook_test::stubRetZero);
        runtime.registerFunction(0x2586F0u, hook_test::stubRetZero);
        runtime.registerFunction(0x255D68u, hook_test::stubNoOp);
        runtime.registerFunction(0x2422A8u, hook_test::stubNoOp);
        runtime.registerFunction(0x299E38u, hook_test::stubNoOp);
        runtime.registerFunction(0x256DD8u, hook_test::stub256DD8AllocChan);
        runtime.registerFunction(0x257478u, hook_test::stubRetOne);
        runtime.registerFunction(0x255A78u, hook_test::stub255A78KeyOn);
        runtime.registerFunction(0x2572F8u, hook_test::stubNoOp);
        runtime.registerFunction(0x256F70u, hook_test::stub256F70WaitSema);
        runtime.registerFunction(0x2A2620u, hook_test::stub2A2620FlushCache);

        runtime.registerFunction(0x258410u, hook_test::stubNoOp);
        runtime.registerFunction(0x2583B8u, hook_test::stubNoOp);
        runtime.registerFunction(0x2583D8u, hook_test::stub2583D8ReadFlag);
        runtime.registerFunction(0x258450u, hook_test::stub258450EndWait);
        runtime.registerFunction(0x1301B8u, hook_test::stubNoOp);
        runtime.registerFunction(0x241EB8u, hook_test::stubRetZero);
        runtime.registerFunction(0x241EC8u, hook_test::stubRetZero);
        runtime.registerFunction(0x241D58u, hook_test::stubNoOp);
        runtime.registerFunction(0x241CF8u, hook_test::stubNoOp);
        runtime.registerFunction(0x108FC8u, hook_test::stubNoOp);
        runtime.registerFunction(0x109068u, hook_test::stubNoOp);
        runtime.registerFunction(0x297C04u, hook_test::stubNoOp);
        runtime.registerFunction(0x241B88u, hook_test::stubRetZero);
        runtime.registerFunction(0x12DEC8u, hook_test::stubNoOp);
        runtime.registerFunction(0x241D48u, hook_test::stubNoOp);

        runtime.registerFunction(0x108918u, hook_test::stubNoOp);
        runtime.registerFunction(0x232FF0u, hook_test::stubRetZero);
        runtime.registerFunction(0x113A20u, hook_test::stubNoOp);
        runtime.registerFunction(0x139F00u, hook_test::stubNoOp);
        runtime.registerFunction(0x25BDC0u, hook_test::stubRetZero);
        runtime.registerFunction(0x108CF8u, hook_test::stubRetZero);
        runtime.registerFunction(0x25BDC8u, hook_test::stubNoOp);
        runtime.registerFunction(0x1127C8u, hook_test::stub1127C8BlockingLoader);
        runtime.registerFunction(0x10BB08u, hook_test::stubNoOp);
        runtime.registerFunction(0x108FA0u, hook_test::stubNoOp);
        runtime.registerFunction(0x298020u, hook_test::stubNoOp);

        // Install all 3 previously-stalled modules.
        msae::decomp::buckets::installHooks(runtime);
        msae::decomp::voices::installHooks(runtime);
        msae::decomp::music::installHooks(runtime);

        // ---------------------------------------------------------------------
        // Test 1 (BUCKETS): Early-boot null/empty guards + 0x23E988 checkpointDue
        // ---------------------------------------------------------------------
        {
            R5900Context ctx{};
            msae::decomp::setRegU32(&ctx, 29, 0x01F00000u);
            msae::decomp::setRegU32(&ctx, 4, 0u);
            msae::decomp::callGuestAddress(0x23E988u, rdram.data(), &ctx, &runtime);
            check(hook_test::g_bucket23EB88Calls == 0u, "buckets_23E988_null", "null bucket returns cleanly");

            // Populate 16-item bucket and run inside EeScheduler::run() so checkpointDue() fires.
            constexpr uint32_t kBucket = 0x00180000u;
            constexpr uint32_t kItems = 0x00181000u;
            constexpr uint32_t kItemBase = 0x00182000u;
            msae::decomp::writeU32(rdram.data(), kBucket + 0x08u, kItems);
            msae::decomp::writeU32(rdram.data(), kBucket + 0x14u, 16u);
            for (uint32_t i = 0u; i < 16u; ++i)
            {
                const uint32_t item = kItemBase + i * 0x80u;
                msae::decomp::writeU32(rdram.data(), kItems + (i << 2), item);
                msae::decomp::writeU8(rdram.data(), item + 0x4Eu, 0xFFu);
            }

            constexpr uint32_t kEntry = 0x00301000u;
            constexpr uint32_t kBucketPeer = 0x00301100u;
            runtime.registerFunction(kEntry, hook_test::entryRunBucket23E988);
            runtime.registerFunction(kBucketPeer, [](uint8_t *, R5900Context *, PS2Runtime *rt)
            {
                rt->eeScheduler().exitCurrent(false);
            });
            hook_test::g_bucket23EB88Calls = 0u;
            hook_test::g_bucketCheckpointsTriggered = 0u;
            hook_test::g_bucketMainCompleted = false;

            R5900Context mainCtx{};
            mainCtx.pc = kEntry;
            msae::decomp::setRegU32(&mainCtx, 29, 0x01F00000u);
            runtime.eeScheduler().reset(rdram.data(), mainCtx);
            int oldPrio = 0;
            runtime.eeScheduler().changePriority(EeScheduler::kMainThreadId, 16, false, oldPrio);
            EeThreadCreateParams peerParams{};
            peerParams.entry = kBucketPeer;
            peerParams.stack = 0x01E80000u;
            peerParams.stackSize = 0x10000u;
            peerParams.priority = 16; // same priority -> triggers time-slice checkpointDue() preemption
            const int peerId = runtime.eeScheduler().createThread(peerParams);
            check(peerId > 0, "buckets_23E988_sched", "peer thread created");
            runtime.eeScheduler().startThread(peerId, 0u, mainCtx, false);
            runtime.eeScheduler().run();

            check(hook_test::g_bucketMainCompleted, "buckets_23E988_sched", "0x23E988 completes under EeScheduler");
            check(hook_test::g_bucket23EB88Calls == 16u, "buckets_23E988_sched", "all 16 items dispatched");
            check(hook_test::g_bucketCheckpointsTriggered > 0u,
                  "buckets_23E988_sched", "checkpointDue fired inside nested call without spinning");
        }

        // ---------------------------------------------------------------------
        // Test 2 (BUCKETS): 0x281830 hook override preservation + 0x289E88/0x289FF0 rings
        // ---------------------------------------------------------------------
        {
            constexpr uint32_t kGsCtx = 0x00184000u;
            constexpr uint32_t kMat = 0x00185000u;
            constexpr uint32_t kTexSlot = 0x00185200u;
            constexpr uint32_t kTexHdr = 0x00185400u;

            msae::decomp::writeU32(rdram.data(), kMat + 0x40u, kTexSlot);
            msae::decomp::writeU32(rdram.data(), kTexSlot + 0x14u, kTexHdr);
            msae::decomp::writeU16(rdram.data(), kTexSlot + 0x20u, 0x0100u); // basePage
            msae::decomp::writeU8(rdram.data(), kTexSlot + 0x24u, 8u);
            msae::decomp::writeU8(rdram.data(), kTexSlot + 0x25u, 8u);
            msae::decomp::writeU8(rdram.data(), kTexSlot + 0x26u, 0x13u); // PSMT8
            msae::decomp::writeU8(rdram.data(), kTexSlot + 0x2Du, 1u);
            msae::decomp::writeU16(rdram.data(), kTexHdr + 0x26u, 0x100u); // hasClut
            msae::decomp::writeU8(rdram.data(), kTexHdr + 0x2Au, 0u);      // mipCount == 0
            msae::decomp::writeU8(rdram.data(), kTexHdr + 0x2Du, 2u);      // clutPageOff
            msae::decomp::writeU8(rdram.data(), kTexHdr + 0x2Eu, 4u);      // clutBlockOff
            msae::decomp::writeU64(rdram.data(), kGsCtx + 0x458u, 0x8100ull << 42);
            msae::decomp::writeU32(rdram.data(), 0x32C7E0u, 1u); // enable mxl path

            R5900Context ctx{};
            msae::decomp::setRegU32(&ctx, 29, 0x01F00000u);
            msae::decomp::setRegU32(&ctx, 4, kGsCtx);
            msae::decomp::setRegU32(&ctx, 5, 0u);
            msae::decomp::setRegU32(&ctx, 6, kMat);
            msae::decomp::callGuestAddress(0x281830u, rdram.data(), &ctx, &runtime);

            const uint64_t writtenTex0 = msae::decomp::readU64(rdram.data(), kGsCtx + 0x390u);
            check(((writtenTex0 >> 35) & 0x3ull) == 3ull, "buckets_281830_hook", "override sets TFX=3");
            check(((writtenTex0 >> 37) & 0x3FFFull) == 0x2044ull, "buckets_281830_hook", "override preserves CBP");
            check(((writtenTex0 >> 61) & 0x7ull) == 1ull, "buckets_281830_hook", "override preserves CLD");

            // 0x289E88 & 0x289FF0: null guards + full DMA ring + valid wrap & DBP patch
            {
                R5900Context nctx{};
                msae::decomp::setRegU32(&nctx, 29, 0x01F00000u);
                msae::decomp::setRegU32(&nctx, 4, 0u);
                msae::decomp::setRegU32(&nctx, 5, kMat);
                msae::decomp::callGuestAddress(0x289E88u, rdram.data(), &nctx, &runtime);
                check(getRegU32(&nctx, 2) == 0u, "buckets_289E88_null", "null vramRing returns 0 safely");
            }

            constexpr uint32_t kRing = 0x00186000u;
            constexpr uint32_t kDmaObj = 0x00186100u;
            constexpr uint32_t kDmaBuf = 0x00187000u;
            constexpr uint32_t kSrcPkts = 0x00188000u;

            // Full DMA buffer (avail < 0x400) returns without committing.
            msae::decomp::writeU32(rdram.data(), kRing + 0x24u, kDmaObj);
            msae::decomp::writeU32(rdram.data(), kDmaObj + 0x04u, kDmaBuf);
            msae::decomp::writeU32(rdram.data(), kDmaObj + 0x14u, kDmaBuf + 0x800u);
            msae::decomp::writeU32(rdram.data(), kDmaObj + 0x1Cu, 0x800u); // cap == used -> avail == 0
            hook_test::g_vramDmaCommits = 0u;
            {
                R5900Context fctx{};
                msae::decomp::setRegU32(&fctx, 29, 0x01F00000u);
                msae::decomp::setRegU32(&fctx, 4, kRing);
                msae::decomp::setRegU32(&fctx, 5, kTexSlot);
                msae::decomp::callGuestAddress(0x289FF0u, rdram.data(), &fctx, &runtime);
                check(hook_test::g_vramDmaCommits == 0u, "buckets_289FF0_full", "full DMA buffer skips emit");
            }

            // Valid VRAM ring wrap + CLUT + 1 mip upload.
            msae::decomp::writeU32(rdram.data(), kRing + 0x04u, 0x0100u); // ringBase[0]
            msae::decomp::writeU32(rdram.data(), kRing + 0x0Cu, 0x011Eu); // cursor near end -> triggers wrap flush
            msae::decomp::writeU32(rdram.data(), kRing + 0x10u, 0x0020u); // ringSize
            msae::decomp::writeU32(rdram.data(), kRing + 0x14u, 0u);      // ringIdx
            msae::decomp::writeU16(rdram.data(), kRing + 0x20u, 5u);      // epoch
            msae::decomp::writeU32(rdram.data(), kDmaObj + 0x14u, kDmaBuf);
            msae::decomp::writeU32(rdram.data(), kDmaObj + 0x1Cu, 0x4000u); // plenty of space

            msae::decomp::writeU16(rdram.data(), kTexSlot + 0x22u, 1u); // stale epoch
            msae::decomp::writeU32(rdram.data(), kTexHdr + 0x14u, kSrcPkts);
            msae::decomp::writeU8(rdram.data(), kTexHdr + 0x2Bu, 1u);   // 1 mip upload
            msae::decomp::writeU8(rdram.data(), kTexHdr + 0x2Cu, 4u);   // needs 4 pages (> 2 remaining)
            msae::decomp::writeU8(rdram.data(), kTexHdr + 0x2Fu, 1u);   // mip 0 pageOff = 1
            msae::decomp::writeU16(rdram.data(), kTexHdr + 0x44u, 0x80u); // clutOff != endOff
            msae::decomp::writeU16(rdram.data(), kTexHdr + 0x42u, 0x100u);
            msae::decomp::writeU64(rdram.data(), kSrcPkts + 0x80u + 32u, 0xABCD000012345678ull);
            msae::decomp::writeU64(rdram.data(), kSrcPkts + 0x00u + 32u, 0x5555000099999999ull);

            hook_test::g_vramFlushCalls = 0u;
            hook_test::g_vramDmaCommits = 0u;
            {
                R5900Context vctx{};
                msae::decomp::setRegU32(&vctx, 29, 0x01F00000u);
                msae::decomp::setRegU32(&vctx, 4, kRing);
                msae::decomp::setRegU32(&vctx, 5, kMat);
                msae::decomp::callGuestAddress(0x289E88u, rdram.data(), &vctx, &runtime);
                check(getRegU32(&vctx, 2) == 1u, "buckets_289E88_wrap", "returns flushed=1 on wrap");
                check(hook_test::g_vramFlushCalls == 1u, "buckets_289E88_wrap", "invoked 0x28A288 flush");
                check(hook_test::g_vramDmaCommits == 1u && hook_test::g_vramDmaLastBytes == 0x100u,
                      "buckets_289FF0_emit", "emitted CLUT + 1 mip = 256 bytes");
                const uint64_t patchedClut = msae::decomp::readU64(rdram.data(), kDmaBuf + 32u);
                const uint64_t expectedClutDbp = static_cast<uint64_t>((0x100u + 2u) << 5);
                check(((patchedClut >> 32) & 0xFFFFull) == expectedClutDbp,
                      "buckets_289FF0_dbp", "CLUT DBP bits [47:32] patched accurately");
                check((patchedClut >> 48) == 0xABCDull, "buckets_289FF0_dbp", "upper 16 bits of q2Lo preserved");
                check(msae::decomp::readU32(rdram.data(), kRing + 0x0Cu) == 0x0104u,
                      "buckets_289E88_cursor", "ring cursor advanced by 4 pages");
            }
        }

        // ---------------------------------------------------------------------
        // Test 3 (VOICES): Early-boot null guards + Pass 2 stack-clobber regression
        // + blocking WaitSema in 0x256F70 via EeScheduler::runNestedCall
        // ---------------------------------------------------------------------
        {
            // Early-boot all-zero counts and null pool pointers.
            msae::decomp::writeU32(rdram.data(), 0x33067Cu, 0u);
            msae::decomp::writeU32(rdram.data(), 0x33064Cu, 0u);
            msae::decomp::writeU32(rdram.data(), 0x33063Cu, 0u);
            msae::decomp::writeU32(rdram.data(), 0x330678u, 0u);
            msae::decomp::writeU32(rdram.data(), 0x330648u, 0u);
            msae::decomp::writeU32(rdram.data(), 0x330638u, 0u);
            msae::decomp::writeU32(rdram.data(), 0x330628u, 0u);
            msae::decomp::writeU32(rdram.data(), 0x32F6A8u, 0u);
            msae::decomp::writeU32(rdram.data(), 0x32F6ACu, 0u);

            hook_test::g_voiceWaitSemaId = -1;
            hook_test::g_voiceFlushCacheCalls = 0u;
            {
                R5900Context ctx{};
                msae::decomp::setRegU32(&ctx, 29, 0x01F00000u);
                msae::decomp::callGuestAddress(0x240528u, rdram.data(), &ctx, &runtime);
                check(hook_test::g_voiceFlushCacheCalls == 1u, "voices_240528_empty", "empty pools return cleanly");
            }

            // Stack-clobber + WaitSema regression:
            // Voice 0 is pending (chan=-1); Voice 1 triggers 0x2423F8 which scribbles
            // [callee_sp - 0x100, callee_sp) with 0xDEADBEEF. Step 5 must still allocate Voice 0!
            constexpr uint32_t kVoicePool = 0x0018A000u;
            constexpr uint32_t kBankTable = 0x0018B000u;
            constexpr uint32_t kBankEntry0 = 0x0018B100u;
            constexpr uint32_t kBankEntry1 = 0x0018B200u;
            msae::decomp::writeU32(rdram.data(), 0x330638u, kVoicePool);
            msae::decomp::writeU32(rdram.data(), 0x33063Cu, 2u);
            msae::decomp::writeU32(rdram.data(), 0x330628u, kBankTable);
            msae::decomp::writeU32(rdram.data(), kBankTable + 0u, kBankEntry0);
            msae::decomp::writeU32(rdram.data(), kBankTable + 4u, kBankEntry1);
            msae::decomp::writeU32(rdram.data(), kBankEntry0 + 0x20u, 0xCAFE0001u);
            msae::decomp::writeS32(rdram.data(), kBankEntry1 + 0x1Cu, 44100);

            // Voice 0: pending key-on (bankIdx=0, chan=-1, flags=0, pairIdx=-1)
            msae::decomp::writeS32(rdram.data(), kVoicePool + 0x00u, 0);
            msae::decomp::writeS32(rdram.data(), kVoicePool + 0x08u, -1);
            msae::decomp::writeU32(rdram.data(), kVoicePool + 0x0Cu, 0u);
            msae::decomp::writeS32(rdram.data(), kVoicePool + 0x14u, -1);

            // Voice 1: active with stop flag 0x40 (triggers 0x2423F8 in Pass 2 AFTER Voice 0 queued!)
            const uint32_t v1 = kVoicePool + 0x40u;
            msae::decomp::writeS32(rdram.data(), v1 + 0x00u, 1);
            msae::decomp::writeS32(rdram.data(), v1 + 0x08u, 5);
            msae::decomp::writeU32(rdram.data(), v1 + 0x0Cu, 0x40u);
            msae::decomp::writeS32(rdram.data(), v1 + 0x14u, -1);

            constexpr uint32_t kVoiceEntry = 0x00302000u;
            constexpr uint32_t kPeerEntry = 0x00302100u;
            runtime.registerFunction(kVoiceEntry, hook_test::entryRunVoices240528);
            runtime.registerFunction(kPeerEntry, hook_test::peerSignalThreadEntry);

            hook_test::g_voiceAllocatedVoiceAddr = 0u;
            hook_test::g_voiceAllocatedChanCalls = 0u;
            hook_test::g_voiceFlushCacheCalls = 0u;
            hook_test::g_voice256F70Calls = 0u;
            hook_test::g_voiceMainCompleted = false;
            hook_test::g_peerSignaled = false;
            hook_test::g_peerCalled23E988 = false;

            R5900Context mainCtx{};
            mainCtx.pc = kVoiceEntry;
            msae::decomp::setRegU32(&mainCtx, 29, 0x01F00000u);
            runtime.eeScheduler().reset(rdram.data(), mainCtx);
            const int semaId = runtime.eeScheduler().createSemaphore(0, 1, 0u, 0u);
            hook_test::g_voiceWaitSemaId = semaId;
            hook_test::g_peerSemaToSignal = semaId;

            EeThreadCreateParams peerParams{};
            peerParams.entry = kPeerEntry;
            peerParams.stack = 0x01E80000u;
            peerParams.stackSize = 0x10000u;
            peerParams.priority = 64; // lower priority than main (16), runs when main blocks on WaitSema
            const int peerId = runtime.eeScheduler().createThread(peerParams);
            runtime.eeScheduler().startThread(peerId, 0u, mainCtx, false);

            runtime.eeScheduler().run();

            check(hook_test::g_voiceMainCompleted, "voices_240528_sched", "0x240528 completed after WaitSema wake");
            check(hook_test::g_peerSignaled, "voices_240528_sched", "peer thread ran and signaled semaphore");
            check(hook_test::g_voiceAllocatedChanCalls == 1u &&
                  hook_test::g_voiceAllocatedVoiceAddr == 0xCAFE0001u,
                  "voices_240528_stack", "pendingQueueAddr survived Pass 2 callee stack frame scribble");
            check(msae::decomp::readS32(rdram.data(), kVoicePool + 0x08u) == 7,
                  "voices_240528_alloc", "Voice 0 received allocated SPU2 channel 7");
            check(hook_test::g_voiceFlushCacheCalls == 1u && hook_test::g_voice256F70Calls == 1u,
                  "voices_240528_once", "0x240528 resumed cleanly without re-executing from start");
        }

        // ---------------------------------------------------------------------
        // Test 4 (MUSIC): 0x241778 cooperative poll loop + 0x241EA8 8-poll bound
        // ---------------------------------------------------------------------
        {
            msae::decomp::music::resetWaitBoundTracker();
            constexpr uint32_t kStreamObj = 0x00190000u;
            msae::decomp::writeS32(rdram.data(), kStreamObj + 0x0Cu, -1); // leftId < 0 -> pump no-op
            msae::decomp::writeS32(rdram.data(), kStreamObj + 0x10u, -1);
            msae::decomp::writeU32(rdram.data(), kStreamObj + 0x14u, 1u); // state == 1 (pre-buffering)
            msae::decomp::writeU32(rdram.data(), 0x336080u, 0u);          // initially not ready!

            constexpr uint32_t kMusicEntry = 0x00303000u;
            constexpr uint32_t kMusicPeer = 0x00303100u;
            runtime.registerFunction(kMusicEntry, hook_test::entryRunMusic241778);
            runtime.registerFunction(kMusicPeer, hook_test::peerSetMusicTickEntry);

            hook_test::g_music2583D8Polls = 0u;
            hook_test::g_music258450Calls = 0u;
            hook_test::g_music241778Completed = false;
            hook_test::g_musicPeerRan = false;

            R5900Context mainCtx{};
            mainCtx.pc = kMusicEntry;
            msae::decomp::setRegU32(&mainCtx, 29, 0x01F00000u);
            runtime.eeScheduler().reset(rdram.data(), mainCtx);
            int oldPrio = 0;
            runtime.eeScheduler().changePriority(EeScheduler::kMainThreadId, 16, false, oldPrio);

            // Spawn peer thread at same priority (16): only runs if 0x241778 calls yieldGuestPoll()!
            EeThreadCreateParams peerParams{};
            peerParams.entry = kMusicPeer;
            peerParams.stack = 0x01E80000u;
            peerParams.stackSize = 0x10000u;
            peerParams.priority = 16;
            const int peerId = runtime.eeScheduler().createThread(peerParams);
            check(peerId > 0, "music_241778_yield", "peer thread created");
            runtime.eeScheduler().startThread(peerId, 0u, mainCtx, false);

            runtime.eeScheduler().run();

            check(hook_test::g_musicPeerRan, "music_241778_yield", "yieldGuestPoll let peer EE thread update 0x336080");
            check(hook_test::g_music241778Completed, "music_241778_done", "0x241778 exited cleanly without deadlock");
            check(msae::decomp::readU32(rdram.data(), kStreamObj + 0x14u) == 2u,
                  "music_241778_bound", "0x241EA8 8-poll safety bound promoted stalled state 1->2");
            check(hook_test::g_music258450Calls == 1u, "music_241778_epilogue", "0x258450 end-wait called");
        }

        // ---------------------------------------------------------------------
        // Test 5 (MUSIC): 0x12FDB8 early-boot null states + 0x1083F0 WaitSema +
        // cross-thread nesting fallback verification
        // ---------------------------------------------------------------------
        {
            // 0x12FDB8 with null stream pool (0x330648 == 0) across states 0..5.
            msae::decomp::writeU32(rdram.data(), 0x330648u, 0u);
            msae::decomp::writeU32(rdram.data(), 0x32692Cu, 0u);
            msae::decomp::writeS32(rdram.data(), 0x327CA4u, 0);
            msae::decomp::writeS32(rdram.data(), 0x327CA8u, 0);
            for (uint32_t st = 0u; st <= 5u; ++st)
            {
                msae::decomp::writeU32(rdram.data(), 0x327CA0u, st);
                R5900Context ctx{};
                msae::decomp::setRegU32(&ctx, 29, 0x01F00000u);
                msae::decomp::callGuestAddress(0x12FDB8u, rdram.data(), &ctx, &runtime);
            }
            check(msae::decomp::readU32(rdram.data(), 0x327CA0u) == 0u,
                  "music_12FDB8_null_pool", "state 5 with null pool safely resets to state 0");

            // 0x1083F0 calling blocking 0x1127C8 (WaitSema) while peer thread enters 0x23E988
            // (verifying cross-thread nesting guard routes peer to g_orig23E988!).
            constexpr uint32_t kLoaderEntry = 0x00304000u;
            constexpr uint32_t kPeerEntry = 0x00302100u;
            runtime.registerFunction(kLoaderEntry, hook_test::entryRunMusic1083F0);
            runtime.registerFunction(kPeerEntry, hook_test::peerSignalThreadEntry);

            hook_test::g_music1083F0Entries = 0u;
            hook_test::g_music1083F0Completed = false;
            hook_test::g_bucketOrig23E988Calls = 0u;
            hook_test::g_peerSignaled = false;
            hook_test::g_peerCalled23E988 = true;
            msae::decomp::writeU32(rdram.data(), 0x32D410u, 0u);

            R5900Context mainCtx{};
            mainCtx.pc = kLoaderEntry;
            msae::decomp::setRegU32(&mainCtx, 29, 0x01F00000u);
            runtime.eeScheduler().reset(rdram.data(), mainCtx);
            const int loaderSema = runtime.eeScheduler().createSemaphore(0, 1, 0u, 0u);
            hook_test::g_musicLoaderSemaId = loaderSema;
            hook_test::g_peerSemaToSignal = loaderSema;

            EeThreadCreateParams peerParams{};
            peerParams.entry = kPeerEntry;
            peerParams.stack = 0x01E80000u;
            peerParams.stackSize = 0x10000u;
            peerParams.priority = 64;
            const int peerId = runtime.eeScheduler().createThread(peerParams);
            runtime.eeScheduler().startThread(peerId, 0u, mainCtx, false);

            runtime.eeScheduler().run();

            check(hook_test::g_music1083F0Completed, "music_1083F0_sched", "0x1083F0 finished after WaitSema wake");
            check(hook_test::g_music1083F0Entries == 1u,
                  "music_1083F0_once", "0x1083F0 did not re-execute 0x1127C8 on wakeup");
            check(msae::decomp::readU32(rdram.data(), 0x32D410u) == 1u,
                  "music_1083F0_epilogue", "0x1083F0 ran epilogue and set rider availability flag");
            check(hook_test::g_bucketOrig23E988Calls == 1u,
                  "cross_thread_nest_guard",
                  "peer thread fell back to g_orig23E988 while main thread held nested hook");
        }
    }

    // =========================================================================
    // A6: Sound Bank Uploader & Sample/Voice/Stream Table Allocators
    // =========================================================================
    namespace soundbank_test
    {
        uint32_t g_spuCursor = 0x00005010u;
        uint32_t g_iopBufAddr = 0x00080000u;
        uint32_t g_flushCount = 0u;
        uint32_t g_freeCalls = 0u;
        uint32_t g_lastSetSpuAddr = 0u;

        void stubFlushCache(uint8_t *, R5900Context *ctx, PS2Runtime *) { msae::decomp::finishHookReturn(ctx); }
        void stubGetSpuAddr(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            setReturnU32(ctx, g_spuCursor);
            msae::decomp::finishHookReturn(ctx);
        }
        void stubAllocIopHeap(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            setReturnU32(ctx, g_iopBufAddr);
            msae::decomp::finishHookReturn(ctx);
        }
        void stubFreeIopHeap(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            ++g_freeCalls;
            setReturnU32(ctx, 0u);
            msae::decomp::finishHookReturn(ctx);
        }
        void stubEeToIopDma(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            setReturnU32(ctx, 1u);
            msae::decomp::finishHookReturn(ctx);
        }
        void stubTransIopToSpu(uint8_t *, R5900Context *ctx, PS2Runtime *) { msae::decomp::finishHookReturn(ctx); }
        void stubFlushRpc(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            ++g_flushCount;
            setReturnU32(ctx, 0u);
            msae::decomp::finishHookReturn(ctx);
        }
        void stubSetSpuAddr(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            g_lastSetSpuAddr = getRegU32(ctx, 4);
            g_spuCursor = g_lastSetSpuAddr;
            msae::decomp::finishHookReturn(ctx);
        }
        void stubPrintf(uint8_t *, R5900Context *ctx, PS2Runtime *) { msae::decomp::finishHookReturn(ctx); }
        void stubNoop(uint8_t *, R5900Context *ctx, PS2Runtime *) { msae::decomp::finishHookReturn(ctx); }
    } // namespace soundbank_test

    void testSoundBankModule()
    {
        // Core 0 SPU2 budget boundary (Hall reverb ESA = 0x1F5220).
        uint32_t endAddr = 0u;
        check(!msae::decomp::soundbank::exceedsCore0SpuBudget(0x001F0000u, 0x521Fu, endAddr) && endAddr == 0x001F521Fu,
              "soundbank_budget_exact", "0x1F521F must fit inside Core 0 SPU2 RAM");
        check(msae::decomp::soundbank::exceedsCore0SpuBudget(0x001F0000u, 0x5220u, endAddr) && endAddr == 0x001F5220u,
              "soundbank_budget_overflow", "0x1F5220 must trigger Core 0 reverb boundary overflow");

        // Sample / Voice / Stream free-slot scanners.
        std::vector<uint8_t> rdram(0x00200000u, 0u);
        check(msae::decomp::soundbank::findFreeSampleSlot(rdram.data(), 0u, 4u) == -1,
              "soundbank_sample_null", "null table returns -1");
        constexpr uint32_t kSampleTbl = 0x00100000u;
        msae::decomp::writeU32(rdram.data(), kSampleTbl + 0u, 0x00110000u);
        msae::decomp::writeU32(rdram.data(), kSampleTbl + 4u, 0x00110040u);
        msae::decomp::writeU32(rdram.data(), kSampleTbl + 8u, 0u);
        check(msae::decomp::soundbank::findFreeSampleSlot(rdram.data(), kSampleTbl, 4u) == 2,
              "soundbank_sample_free", "finds first zero sample slot (index 2)");
        msae::decomp::writeU32(rdram.data(), kSampleTbl + 8u, 0x00110080u);
        msae::decomp::writeU32(rdram.data(), kSampleTbl + 12u, 0x001100C0u);
        check(msae::decomp::soundbank::findFreeSampleSlot(rdram.data(), kSampleTbl, 4u) == -1,
              "soundbank_sample_full", "full sample table returns -1");

        constexpr uint32_t kVoiceTbl = 0x00101000u;
        msae::decomp::writeS32(rdram.data(), kVoiceTbl + 0x00u, 3);
        msae::decomp::writeS32(rdram.data(), kVoiceTbl + 0x40u, -1);
        check(msae::decomp::soundbank::findFreeVoiceSlot(rdram.data(), kVoiceTbl, 2u) == 1,
              "soundbank_voice_free", "finds voice slot with field0 == -1");

        constexpr uint32_t kStreamTbl = 0x00102000u;
        msae::decomp::writeS32(rdram.data(), kStreamTbl + 0x00u + 0x0Cu, -1);
        msae::decomp::writeS32(rdram.data(), kStreamTbl + 0x00u + 0x10u, 45); // right still active
        msae::decomp::writeS32(rdram.data(), kStreamTbl + 0x20u + 0x0Cu, -1);
        msae::decomp::writeS32(rdram.data(), kStreamTbl + 0x20u + 0x10u, -1);
        check(msae::decomp::soundbank::findFreeStreamSlot(rdram.data(), kStreamTbl, 2u) == 1,
              "soundbank_stream_free", "requires both +0x0C and +0x10 == -1");

        // Live 0x23FAA0 hook upload flow (happy path + overflow rejection).
        PS2Runtime runtime;
        runtime.registerFunction(0x23FAA0u, soundbank_test::stubNoop);
        runtime.registerFunction(0x23FBE8u, soundbank_test::stubNoop);
        runtime.registerFunction(0x23FC38u, soundbank_test::stubNoop);
        runtime.registerFunction(0x23FC90u, soundbank_test::stubNoop);
        runtime.registerFunction(0x2A2620u, soundbank_test::stubFlushCache);
        runtime.registerFunction(0x258690u, soundbank_test::stubGetSpuAddr);
        runtime.registerFunction(0x2A7800u, soundbank_test::stubAllocIopHeap);
        runtime.registerFunction(0x2A78E8u, soundbank_test::stubFreeIopHeap);
        runtime.registerFunction(0x257B40u, soundbank_test::stubEeToIopDma);
        runtime.registerFunction(0x257FC0u, soundbank_test::stubTransIopToSpu);
        runtime.registerFunction(0x256F70u, soundbank_test::stubFlushRpc);
        runtime.registerFunction(0x2562C8u, soundbank_test::stubSetSpuAddr);
        runtime.registerFunction(0x2987C8u, soundbank_test::stubPrintf);

        std::vector<uint8_t> fullRdram(PS2_RAM_SIZE, 0u);
        msae::decomp::soundbank::installHooks(runtime);
        if (msae::decomp::soundbank::isEnabled())
        {
            soundbank_test::g_spuCursor = 0x00005010u;
            soundbank_test::g_flushCount = 0u;
            soundbank_test::g_freeCalls = 0u;
            soundbank_test::g_lastSetSpuAddr = 0u;

            R5900Context ctx{};
            msae::decomp::setRegU32(&ctx, 29, 0x01F00000u);
            msae::decomp::setRegU32(&ctx, 4, 0x00150000u);
            msae::decomp::setRegU32(&ctx, 5, 0x00004000u);
            msae::decomp::callGuestAddress(0x23FAA0u, fullRdram.data(), &ctx, &runtime);
            check(getRegU32(&ctx, 2) == 0x00005010u, "soundbank_23FAA0_ok", "returns starting SPU2 addr");
            check(soundbank_test::g_flushCount == 3u, "soundbank_23FAA0_flushes", "calls 0x256F70 3 times (2 DMA + 1 cursor)");
            check(soundbank_test::g_freeCalls == 1u, "soundbank_23FAA0_free", "frees IOP staging heap via 0x2A78E8");
            check(soundbank_test::g_lastSetSpuAddr == 0x00009010u, "soundbank_23FAA0_cursor", "advances SPU2 cursor");

            // Overflow case
            soundbank_test::g_spuCursor = 0x001F5000u;
            msae::decomp::writeU32(fullRdram.data(), 0x0032D2F0u, 0u);
            msae::decomp::setRegU32(&ctx, 5, 0x00001000u);
            msae::decomp::callGuestAddress(0x23FAA0u, fullRdram.data(), &ctx, &runtime);
            check(getRegU32(&ctx, 2) == 0u, "soundbank_23FAA0_oom", "returns 0 on Core 0 overflow");
            check(msae::decomp::readU32(fullRdram.data(), 0x0032D2F0u) == 0x1000u,
                  "soundbank_23FAA0_oom_stat", "accumulates overflow bytes at 0x32D2F0");
        }
    }

    // =========================================================================
    // G6: Vehicle Geometry & Skinning Helpers (All 12 Skin A & Skin B Kernels)
    // =========================================================================
    void testVehicleSkinModule()
    {
        const float blend[4] = {0.5f, 0.5f, 0.5f, 0.0f};

        // --- Skin A Kernel 0: 0x286B00 (float pos-only, 3 vertices exercises AVX2 pair + scalar tail) ---
        {
            float src[3 * 8] = {
                1.0f, 2.0f, 3.0f, 0.0f,  2.0f, -4.0f, 6.0f, 99.0f,
                -1.0f, 0.5f, 4.0f, 0.0f, 4.0f, 1.0f, -2.0f, 88.0f,
                0.25f, -0.5f, 1.0f, 0.0f, 1.5f, 2.0f, 0.0f, 77.0f,
            };
            const uint32_t sentinelW[3] = {0x00008000u, 0x12345678u, 0x00000001u};
            for (int i = 0; i < 3; ++i)
                std::memcpy(&src[i * 8 + 3], &sentinelW[i], 4u);

            uint8_t dstPos[3 * 16] = {};
            msae::decomp::vehskin::runSkinA_286B00_FloatPos(
                reinterpret_cast<const uint8_t *>(src), blend, 3u, dstPos);

            float out0[4], out2[4];
            uint32_t outW[3] = {};
            std::memcpy(out0, dstPos + 0, 16u);
            std::memcpy(out2, dstPos + 32, 16u);
            for (int i = 0; i < 3; ++i)
                std::memcpy(&outW[i], dstPos + i * 16 + 12, 4u);
            check(std::fabs(out0[0] - 2.0f) < 1e-6f && std::fabs(out0[1] - 0.0f) < 1e-6f && std::fabs(out0[2] - 6.0f) < 1e-6f,
                  "vehskin_286B00", "v0 float morph blend");
            check(std::fabs(out2[0] - 1.0f) < 1e-6f && std::fabs(out2[1] - 0.5f) < 1e-6f && std::fabs(out2[2] - 1.0f) < 1e-6f,
                  "vehskin_286B00_tail", "v2 scalar tail morph blend");
            check(outW[0] == sentinelW[0] && outW[1] == sentinelW[1] && outW[2] == sentinelW[2],
                  "vehskin_286B00_w", "bitwise w lane preserved");
        }

        // --- Skin A Kernel 1: 0x286BC0 (float pos+norm) ---
        {
            float src[16] = {
                1.0f, 0.0f, 0.0f, 0.0f, 2.0f, 0.0f, 0.0f, 0.0f,
                0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f,
            };
            const uint32_t wBits = 0x00008000u;
            std::memcpy(&src[3], &wBits, 4u);
            uint8_t dstPos[16] = {}, dstNorm[4] = {};
            msae::decomp::vehskin::runSkinA_286BC0_FloatPosNorm(
                reinterpret_cast<const uint8_t *>(src), blend, 1u, dstPos, dstNorm);
            float outP[4];
            std::memcpy(outP, dstPos, 16u);
            check(std::fabs(outP[0] - 2.0f) < 1e-6f, "vehskin_286BC0_pos", "blended float pos");
            check(static_cast<int8_t>(dstNorm[0]) == 0 && static_cast<int8_t>(dstNorm[1]) == 127 &&
                      static_cast<int8_t>(dstNorm[2]) == 0 && dstNorm[3] == 0u,
                  "vehskin_286BC0_norm", "unit +Y normal quantized to (0,127,0,0)");
        }

        // --- Skin A Kernel 2 & 3: 0x286DD8 (packed pos-only) & 0x2870D0 (packed pos+norm) ---
        {
            int16_t srcPosOnly[8] = {4096, 0, -4096, static_cast<int16_t>(0x8000u), 4096, 8192, 0, 0};
            uint8_t dstP[8] = {};
            msae::decomp::vehskin::runSkinA_286DD8_PackedPos(
                reinterpret_cast<const uint8_t *>(srcPosOnly), blend, 1u, dstP);
            int16_t outP[4];
            std::memcpy(outP, dstP, 8u);
            // (1.0 + 0.5*1.0)*4096 >> 4 = 384; (0 + 0.5*2.0)*4096 >> 4 = 256; (-1.0)*4096 >> 4 = -256
            check(outP[0] == 384 && outP[1] == 256 && outP[2] == -256 &&
                      static_cast<uint16_t>(outP[3]) == 0x8000u,
                  "vehskin_286DD8", "packed pos-only morph + origW preserved");

            int16_t srcPosNorm[16] = {
                4096, 0, 0, 0x0042, 4096, 0, 0, 0,
                0, 0, 4096, 0, 0, 0, 4096, 0,
            };
            uint8_t dstP2[8] = {}, dstN2[4] = {};
            msae::decomp::vehskin::runSkinA_2870D0_PackedPosNorm(
                reinterpret_cast<const uint8_t *>(srcPosNorm), blend, 1u, dstP2, dstN2);
            std::memcpy(outP, dstP2, 8u);
            check(outP[0] == 384 && outP[3] == 0x0042 &&
                      static_cast<int8_t>(dstN2[2]) == 127 && dstN2[3] == 0u,
                  "vehskin_2870D0", "packed pos+norm morph");
        }

        // --- Skin B (8 kernels): build 2 bone matrices in VU0 data ---
        // Matrix 0 at q0 (index 0): translation (+2, 0, 0), identity rotation
        // Matrix 1 at q4 (index 4): translation (0, +4, 0), 90-deg Z rotation (x'=-y, y'=x)
        alignas(16) float vu0Data[64] = {};
        // m0 (q0..q3)
        vu0Data[0] = 1.0f; vu0Data[5] = 1.0f; vu0Data[10] = 1.0f; vu0Data[15] = 1.0f;
        vu0Data[12] = 2.0f;
        // m1 (q4..q7): col0=(0,1,0,0), col1=(-1,0,0,0), col2=(0,0,1,0), col3=(0,4,0,1)
        vu0Data[16 + 1] = 1.0f;
        vu0Data[16 + 4] = -1.0f;
        vu0Data[16 + 10] = 1.0f;
        vu0Data[16 + 13] = 4.0f;
        vu0Data[16 + 15] = 1.0f;

        // Skin B 0x289210 (packed 2-bone pos-only) & 0x2893B0 (packed 2-bone pos+norm)
        {
            uint8_t blk32[32] = {};
            int16_t p0[4] = {4096, 0, 0, 0x1111};
            int16_t p1[4] = {0, 4096, 0, 0x2222};
            uint16_t w[4] = {2048, 2048, 4096, 0}; // v0: 0.5*m0 + 0.5*m1; v1: 1.0*m1
            std::memcpy(blk32 + 0x00, p0, 8u);
            std::memcpy(blk32 + 0x08, p1, 8u);
            std::memcpy(blk32 + 0x10, w, 8u);
            blk32[0x18] = 0u; blk32[0x19] = 4u; blk32[0x1A] = 4u; blk32[0x1B] = 0u;

            uint8_t dstP[16] = {};
            msae::decomp::vehskin::runSkinB_289210_Packed2BonePos(blk32, vu0Data, 2u, dstP);
            int16_t o0[4], o1[4];
            std::memcpy(o0, dstP, 8u);
            std::memcpy(o1, dstP + 8, 8u);
            // v0: m0*(1,0,0)=(3,0,0), m1*(1,0,0)=(0,5,0) -> avg=(1.5, 2.5, 0) -> *256 = (384, 640, 0)
            // v1: m1*(0,1,0)=(-1,4,0) -> *256 = (-256, 1024, 0)
            check(o0[0] == 384 && o0[1] == 640 && o0[3] == 0x1111 &&
                      o1[0] == -256 && o1[1] == 1024 && o1[3] == 0x2222,
                  "vehskin_289210", "packed 2-bone pos-only");

            uint8_t blk48[48] = {};
            std::memcpy(blk48, blk32, 32u);
            int16_t n0[4] = {4096, 0, 0, 0};
            int16_t n1[4] = {4096, 0, 0, 0};
            std::memcpy(blk48 + 0x20, n0, 8u);
            std::memcpy(blk48 + 0x28, n1, 8u);
            uint8_t dstN[8] = {};
            msae::decomp::vehskin::runSkinB_2893B0_Packed2BonePosNorm(blk48, vu0Data, 2u, dstP, dstN);
            check(static_cast<int8_t>(dstN[0]) == 127 && static_cast<int8_t>(dstN[1]) == 0 &&
                      static_cast<int8_t>(dstN[4]) == 0 && static_cast<int8_t>(dstN[5]) == 127,
                  "vehskin_2893B0", "packed 2-bone pos+norm rotates v1 normal by m1");
        }

        // Skin B 0x289618 (packed 4-bone pos-only) & 0x289770 (packed 4-bone pos+norm)
        {
            uint8_t v32[32] = {};
            int16_t pos[4] = {4096, 0, 0, 0x3333};
            uint16_t w[4] = {2048, 2048, 0, 0};
            int16_t nrm[4] = {4096, 0, 0, 0};
            std::memcpy(v32 + 0x00, pos, 8u);
            std::memcpy(v32 + 0x08, w, 8u);
            v32[0x10] = 4u; v32[0x11] = 0u; v32[0x12] = 0u; v32[0x13] = 0u;
            std::memcpy(v32 + 0x18, nrm, 8u);

            uint8_t dstP[8] = {}, dstN[4] = {};
            msae::decomp::vehskin::runSkinB_289618_Packed4BonePos(v32, vu0Data, 1u, dstP);
            int16_t o[4];
            std::memcpy(o, dstP, 8u);
            check(o[0] == 384 && o[1] == 640 && o[3] == 0x3333, "vehskin_289618", "packed 4-bone pos-only");

            msae::decomp::vehskin::runSkinB_289770_Packed4BonePosNorm(v32, vu0Data, 1u, dstP, dstN);
            check(static_cast<int8_t>(dstN[0]) == 0 && static_cast<int8_t>(dstN[1]) == 127,
                  "vehskin_289770", "packed 4-bone pos+norm uses bone 0 rotation");
        }

        // Skin B 0x289950 (float 2-bone pos-only) & 0x289A38 (float 2-bone pos+norm)
        {
            uint8_t blk64[64] = {};
            float p0[4] = {1.0f, 0.0f, 0.0f, 0.0f};
            float p1[4] = {0.0f, 1.0f, 0.0f, 0.0f};
            uint32_t w0 = 0x00008000u, w1 = 0x00000001u;
            std::memcpy(&p0[3], &w0, 4u);
            std::memcpy(&p1[3], &w1, 4u);
            float wts[4] = {0.5f, 0.5f, 1.0f, 0.0f};
            std::memcpy(blk64 + 0x00, p0, 16u);
            std::memcpy(blk64 + 0x10, p1, 16u);
            std::memcpy(blk64 + 0x20, wts, 16u);
            blk64[0x30] = 0u; blk64[0x31] = 4u; blk64[0x32] = 4u; blk64[0x33] = 0u;

            uint8_t dstP[32] = {};
            msae::decomp::vehskin::runSkinB_289950_Float2BonePos(blk64, vu0Data, 2u, dstP);
            float out0[4], out1[4];
            uint32_t ow0 = 0u, ow1 = 0u;
            std::memcpy(out0, dstP + 0, 16u);
            std::memcpy(out1, dstP + 16, 16u);
            std::memcpy(&ow0, dstP + 12, 4u);
            std::memcpy(&ow1, dstP + 28, 4u);
            check(std::fabs(out0[0] - 1.5f) < 1e-6f && std::fabs(out0[1] - 2.5f) < 1e-6f && ow0 == w0,
                  "vehskin_289950_v0", "float 2-bone pos v0 + origW");
            check(std::fabs(out1[0] + 1.0f) < 1e-6f && std::fabs(out1[1] - 4.0f) < 1e-6f && ow1 == w1,
                  "vehskin_289950_v1", "float 2-bone pos v1 + origW");

            uint8_t blk80[80] = {};
            std::memcpy(blk80, blk64, 52u);
            float n0[3] = {1.0f, 0.0f, 0.0f};
            float n1[3] = {1.0f, 0.0f, 0.0f};
            std::memcpy(blk80 + 0x34, n0, 12u);
            std::memcpy(blk80 + 0x44, n1, 12u);
            uint8_t dstN[8] = {};
            msae::decomp::vehskin::runSkinB_289A38_Float2BonePosNorm(blk80, vu0Data, 2u, dstP, dstN);
            check(static_cast<int8_t>(dstN[0]) == 127 && dstN[3] == 0u &&
                      static_cast<int8_t>(dstN[5]) == 127 && dstN[7] == 0u,
                  "vehskin_289A38", "float 2-bone pos+norm qfsrv normals & b3=0");
        }

        // Skin B 0x289BB8 (float 4-bone pos-only) & 0x289C80 (float 4-bone pos+norm)
        {
            uint8_t v48[48] = {};
            float p[4] = {1.0f, 0.0f, 0.0f, 0.0f};
            uint32_t origW = 0xCAFEBABEu;
            std::memcpy(&p[3], &origW, 4u);
            float wts[4] = {0.5f, 0.5f, 0.0f, 0.0f};
            float n[3] = {1.0f, 0.0f, 0.0f};
            std::memcpy(v48 + 0x00, p, 16u);
            std::memcpy(v48 + 0x10, wts, 16u);
            v48[0x20] = 4u; v48[0x21] = 0u; v48[0x22] = 0u; v48[0x23] = 0u;
            std::memcpy(v48 + 0x24, n, 12u);

            uint8_t dstP[16] = {}, dstN[4] = {};
            msae::decomp::vehskin::runSkinB_289BB8_Float4BonePos(v48, vu0Data, 1u, dstP);
            float outP[4];
            uint32_t outW = 0u;
            std::memcpy(outP, dstP, 16u);
            std::memcpy(&outW, dstP + 12, 4u);
            check(std::fabs(outP[0] - 1.5f) < 1e-6f && std::fabs(outP[1] - 2.5f) < 1e-6f && outW == origW,
                  "vehskin_289BB8", "float 4-bone pos-only + origW");

            msae::decomp::vehskin::runSkinB_289C80_Float4BonePosNorm(v48, vu0Data, 1u, dstP, dstN);
            check(static_cast<int8_t>(dstN[0]) == 0 && static_cast<int8_t>(dstN[1]) == 127 && dstN[3] == 0u,
                  "vehskin_289C80", "float 4-bone pos+norm qfsrv normal & b3=0");
        }
    }

    // =========================================================================
    // G7: Frame Sync & Double-Buffer Present (0x2841E0, 0x284208, 0x249B80)
    // =========================================================================
    namespace framepacing_test
    {
        uint32_t g_wakeupTid = 0u;
        uint32_t g_setAlarmTicks = 0u;
        uint32_t g_setAlarmHandler = 0u;
        uint32_t g_setAlarmArg = 0u;
        uint32_t g_sleepCalls = 0u;
        uint32_t g_flipCallbackIdx = 99u;
        uint32_t g_kickCalls = 0u;

        void stubNoop(uint8_t *, R5900Context *ctx, PS2Runtime *) { msae::decomp::finishHookReturn(ctx); }
        void stubWakeup(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            g_wakeupTid = getRegU32(ctx, 4);
            msae::decomp::finishHookReturn(ctx);
        }
        void stubGetTid(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            setReturnU32(ctx, 7u);
            msae::decomp::finishHookReturn(ctx);
        }
        void stubSetAlarm(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            g_setAlarmTicks = getRegU32(ctx, 4);
            g_setAlarmHandler = getRegU32(ctx, 5);
            g_setAlarmArg = getRegU32(ctx, 6);
            setReturnU32(ctx, 1u);
            msae::decomp::finishHookReturn(ctx);
        }
        void stubSleep(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            ++g_sleepCalls;
            msae::decomp::finishHookReturn(ctx);
        }
        void stubKickOk(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            ++g_kickCalls;
            setReturnU32(ctx, 1u);
            msae::decomp::finishHookReturn(ctx);
        }
        void stubFlipCb(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            g_flipCallbackIdx = getRegU32(ctx, 4);
            msae::decomp::finishHookReturn(ctx);
        }
    } // namespace framepacing_test

    void testFramePacingModule()
    {
        // Pure helpers.
        check(msae::decomp::framepacing::computeAlarmHsyncTicks(16u) == 0x0100u,
              "framepacing_alarm_ticks", "16 << 4 == 0x100");
        check(msae::decomp::framepacing::computeAlarmHsyncTicks(0x1234u) == 0x2340u,
              "framepacing_alarm_mask", "masked to 0xFFF0");
        check(msae::decomp::framepacing::computeDmaBufferAvailBytes(0x1000u, 0x1100u, 0x1000u) == 0x0B00u,
              "framepacing_dma_avail", "cap - ((cur-base)+1024)");
        check(msae::decomp::framepacing::computeDmaBufferAvailBytes(0x1000u, 0x1E00u, 0x1000u) == 0u,
              "framepacing_dma_underflow", "underflow clamps to 0 via 0xF0000000 mask");
        check(msae::decomp::framepacing::flipDoubleBufferIndex(0u) == 1u &&
                  msae::decomp::framepacing::flipDoubleBufferIndex(1u) == 0u,
              "framepacing_flip_idx", "toggles 0 <-> 1");

        // Live hook test for 0x2841E0, 0x284208, 0x249B80.
        PS2Runtime runtime;
        runtime.memory().initialize();
        runtime.registerFunction(0x2841E0u, framepacing_test::stubNoop);
        runtime.registerFunction(0x284208u, framepacing_test::stubNoop);
        runtime.registerFunction(0x249B80u, framepacing_test::stubNoop);
        runtime.registerFunction(0x2A2FF8u, framepacing_test::stubWakeup);
        runtime.registerFunction(0x2A2290u, framepacing_test::stubGetTid);
        runtime.registerFunction(0x2A2120u, framepacing_test::stubSetAlarm);
        runtime.registerFunction(0x2A22C0u, framepacing_test::stubSleep);
        runtime.registerFunction(0x251330u, framepacing_test::stubNoop);
        runtime.registerFunction(0x251988u, framepacing_test::stubNoop);
        runtime.registerFunction(0x251A40u, framepacing_test::stubNoop);
        runtime.registerFunction(0x289E68u, framepacing_test::stubNoop);
        runtime.registerFunction(0x10A1A0u, framepacing_test::stubNoop);
        runtime.registerFunction(0x284BE0u, framepacing_test::stubNoop);
        runtime.registerFunction(0x27FD38u, framepacing_test::stubNoop);
        runtime.registerFunction(0x27FC20u, framepacing_test::stubNoop);
        runtime.registerFunction(0x2BAAD0u, framepacing_test::stubKickOk);
        runtime.registerFunction(0x2BABF8u, framepacing_test::stubNoop);
        runtime.registerFunction(0x251328u, framepacing_test::stubFlipCb);
        runtime.registerFunction(0x249EE8u, framepacing_test::stubNoop);

        msae::decomp::framepacing::installHooks(runtime);
        if (msae::decomp::framepacing::isEnabled())
        {
            uint8_t *rdram = runtime.memory().getRDRAM();
            // 0x2841E0: iWakeupThread(a2)
            {
                framepacing_test::g_wakeupTid = 0u;
                R5900Context ctx{};
                msae::decomp::setRegU32(&ctx, 6, 12u);
                msae::decomp::callGuestAddress(0x2841E0u, rdram, &ctx, &runtime);
                check(framepacing_test::g_wakeupTid == 12u, "framepacing_2841E0", "wakes threadId in $a2");
            }
            // 0x284208: GetThreadId -> SetAlarm((ticks<<4)&0xFFF0, 0x2841E0, tid) -> SleepThread
            {
                framepacing_test::g_sleepCalls = 0u;
                R5900Context ctx{};
                msae::decomp::setRegU32(&ctx, 4, 20u);
                msae::decomp::callGuestAddress(0x284208u, rdram, &ctx, &runtime);
                check(framepacing_test::g_setAlarmTicks == 320u &&
                          framepacing_test::g_setAlarmHandler == 0x2841E0u &&
                          framepacing_test::g_setAlarmArg == 7u &&
                          framepacing_test::g_sleepCalls == 1u,
                      "framepacing_284208", "schedules SetAlarm with 0x2841E0 and sleeps");
            }
            // 0x249B80: full sync, GIF qword copy, uncached pointer patch, double-buffer flip
            {
                constexpr uint32_t kDmaBuf = 0x00190000u;
                constexpr uint32_t kDmaMem = 0x00191000u;
                constexpr uint32_t kGsCtx = 0x00194000u;
                msae::decomp::writeU32(rdram, 0x0032C18Cu, 0u); // VBlank clear
                msae::decomp::writeU32(rdram, 0x0032C188u, 0u);
                msae::decomp::writeU32(rdram, 0x0032C198u, 0u);
                msae::decomp::writeU32(rdram, 0x0032C190u, 1u);
                msae::decomp::writeU32(rdram, 0x0032C1ECu, kDmaBuf);
                msae::decomp::writeU32(rdram, 0x0032C1E8u, kGsCtx);
                msae::decomp::writeU32(rdram, 0x0032C170u, 0x001A0000u);
                msae::decomp::writeU32(rdram, 0x0032C174u, 0x001B0000u);
                msae::decomp::writeU32(rdram, 0x0032C178u, 0x12345678u);
                msae::decomp::writeU32(rdram, 0x0032D990u, 0u);
                msae::decomp::writeU32(rdram, 0x0032C1E0u, 41u);

                msae::decomp::writeU32(rdram, kDmaBuf + 0x00u, kDmaMem);
                msae::decomp::writeU32(rdram, kDmaBuf + 0x10u, kDmaMem);
                msae::decomp::writeU32(rdram, kDmaBuf + 0x18u, 0x2000u);
                msae::decomp::writeU64(rdram, kGsCtx + 0x640u, 0x1122334455667788ull);
                msae::decomp::writeU64(rdram, kGsCtx + 0x650u, 0xAABBCCDDEEFF0011ull);

                framepacing_test::g_kickCalls = 0u;
                framepacing_test::g_flipCallbackIdx = 99u;
                R5900Context ctx{};
                msae::decomp::setRegU32(&ctx, 4, 0u);
                msae::decomp::setRegU32(&ctx, 5, 0u);
                msae::decomp::setRegU32(&ctx, 6, 0u);
                msae::decomp::callGuestAddress(0x249B80u, rdram, &ctx, &runtime);

                check(framepacing_test::g_kickCalls == 1u, "framepacing_249B80_kick", "kicked 32-byte GIF packet");
                check(msae::decomp::readU64(rdram, kDmaMem) == 0x1122334455667788ull &&
                          msae::decomp::readU64(rdram, kDmaMem + 16u) == 0xAABBCCDDEEFF0011ull,
                      "framepacing_249B80_qwords", "copied 2 qwords from gsCtx+0x640..0x65F");
                check(msae::decomp::readU32(rdram, kGsCtx + 0x484u) == ((kDmaMem | 0x20000000u) + 24u),
                      "framepacing_249B80_uncached", "stored uncached cur+24 to gsCtx+0x484");
                check(msae::decomp::readU32(rdram, kDmaBuf + 0x10u) == kDmaMem + 32u,
                      "framepacing_249B80_advance", "advanced DMA cursor by 32 bytes");
                check(msae::decomp::readU32(rdram, 0x0032D990u) == 1u &&
                          framepacing_test::g_flipCallbackIdx == 1u &&
                          msae::decomp::readU32(rdram, 0x0032C17Cu) == 0x001B0000u &&
                          msae::decomp::readU32(rdram, 0x0032C180u) == 0x001A0000u,
                      "framepacing_249B80_flip", "flipped double-buffer index and pointers");
                check(msae::decomp::readU32(rdram, 0x0032C1E0u) == 42u &&
                          msae::decomp::readU32(rdram, 0x0032C18Cu) == 1u,
                      "framepacing_249B80_counter", "incremented frame counter and armed VBlank flag");
            }
        }
    }

    // =========================================================================
    // G8: Upstream Camera Controllers & Culling Read-Only Seam
    // =========================================================================
    namespace camctrl_test
    {
        void stubNoop(uint8_t *, R5900Context *ctx, PS2Runtime *) { msae::decomp::finishHookReturn(ctx); }
    }

    void testCameraCtrlModule()
    {
        // 1. Culling 0x253448 read-only seam
        {
            std::vector<uint8_t> rdram(32u * 1024u * 1024u, 0u);
            const auto empty = msae::decomp::culling::readCullCameraInputs(rdram.data());
            check(!empty.valid && empty.camPtr == 0u, "cull_seam_null", "null camPtr reports valid=false");

            constexpr uint32_t kCam = 0x001A1000u;
            msae::decomp::writeU32(rdram.data(), 0x32C4D8u, kCam);
            msae::decomp::writeF32(rdram.data(), kCam + 0xC0u, 1.0471976f);
            msae::decomp::writeF32(rdram.data(), kCam + 0xC4u, 0.25f);
            msae::decomp::writeF32(rdram.data(), kCam + 0xC8u, 1200.0f);
            msae::decomp::writeF32(rdram.data(), 0x331C40u, 2.5f);
            msae::decomp::writeF32(rdram.data(), 0x331CC0u, -0.75f);

            const auto snap = msae::decomp::culling::readCullCameraInputs(rdram.data());
            check(snap.valid && snap.camPtr == kCam &&
                      std::fabs(snap.fovY - 1.0471976f) < 1e-6f &&
                      std::fabs(snap.nearZ - 0.25f) < 1e-6f &&
                      std::fabs(snap.farZ - 1200.0f) < 1e-6f &&
                      std::fabs(snap.viewMat[0] - 2.5f) < 1e-6f &&
                      std::fabs(snap.frustumPlanes[0][0] + 0.75f) < 1e-6f,
                  "cull_seam_read", "readCullCameraInputs extracts exact guest camera/frustum fields");
        }

        // 2. VU0 SinCos polynomial accuracy across quadrants
        {
            constexpr float kPi = 3.14159265f;
            const float angles[] = {0.0f, kPi * 0.5f, kPi, -kPi * 0.5f, 1.0f, -2.3f};
            bool allNear = true;
            for (float a : angles)
            {
                if (std::fabs(msae::decomp::cameractrl::vu0SinExact(a) - std::sin(a)) > 2e-4f)
                    allNear = false;
            }
            check(allNear, "camctrl_vu0_sin", "vu0SinExact matches sin(x) across quadrants");
        }

        // 3. Camera shake oscillator, lerp, decay, and maxAmp clamp
        {
            float outX = 0.0f, outY = 0.0f, curAmp = 0.0f, targetAmp = 1.0f;
            float phases[4] = {1.57079637f, 0.0f, 1.57079637f, 0.0f};
            const float freqSteps[4] = {1.0f, 2.0f, 3.0f, 4.0f};
            msae::decomp::cameractrl::tickCameraShake(outX, outY, curAmp, targetAmp, phases, freqSteps, 0.2f, 0.4f, 1.0f);
            // curAmp = 0 + (1 - 0)*0.3 = 0.3; effAmp = min(0.2 + 0.3, 0.4) = 0.4; targetAmp = 1*(1-0.15) = 0.85
            check(std::fabs(curAmp - 0.3f) < 1e-5f &&
                      std::fabs(targetAmp - 0.85f) < 1e-5f &&
                      std::fabs(outY - 0.4f) < 1e-3f &&
                      std::fabs(outX - 0.8f) < 2e-3f &&
                      std::fabs(phases[3] - 4.0f) < 1e-5f,
                  "camctrl_shake_tick", "lerp, decay, maxAmp clamp, oscillator output, and phase advance");
        }

        // 4. Boost FOV kick & asymmetric smooth FOV tracking
        {
            constexpr float kDegToRad = 0.0174532925f;
            const float fovIdle = msae::decomp::cameractrl::computeBoostFovTargetRad(0.0f, 0.0f, 60.0f, 90.0f, kDegToRad);
            const float fovMax = msae::decomp::cameractrl::computeBoostFovTargetRad(60.0f, 3.0f, 60.0f, 90.0f, kDegToRad);
            check(std::fabs(fovIdle - 60.0f * kDegToRad) < 1e-5f &&
                      std::fabs(fovMax - 90.0f * kDegToRad) < 1e-5f,
                  "camctrl_boost_fov", "min/max boost FOV blend bounds");

            const float stepUp = msae::decomp::cameractrl::stepSmoothedFovRad(1.0f, 2.0f, 5.0f);
            const float stepDownSlow = msae::decomp::cameractrl::stepSmoothedFovRad(2.0f, 1.0f, 30.0f);
            const float stepDownFast = msae::decomp::cameractrl::stepSmoothedFovRad(2.0f, 1.0f, 5.0f);
            check(std::fabs(stepUp - 1.03f) < 1e-5f &&
                      std::fabs(stepDownSlow - 1.97f) < 1e-5f &&
                      std::fabs(stepDownFast - 1.90f) < 1e-5f,
                  "camctrl_fov_smooth", "slow 0.03 vs low-speed decel 0.10 rate");
        }

        // 5. Camera terrain collision pull-in & basis orthonormalization
        {
            const float target[3] = {0.0f, 0.0f, 0.0f};
            float camPos[3] = {0.0f, 0.0f, 5.0f};
            const float rayEnd[3] = {0.0f, 0.0f, 6.0f};
            const float hitPos[3] = {0.0f, 0.0f, 3.0f};
            float lookDir[3] = {};
            msae::decomp::cameractrl::applyCameraCollisionPull(target, camPos, rayEnd, hitPos, 4.5f, lookDir);
            // pullLen = |6 - 3| = 3 <= 4.5 -> camPos.z = 5 - 3 = 2; lookDir = (0, 0, -1)
            check(std::fabs(camPos[2] - 2.0f) < 1e-5f && std::fabs(lookDir[2] + 1.0f) < 1e-5f,
                  "camctrl_collision_pull", "pulls camera forward along hit vector and recomputes lookDir");

            float basis[3][4] = {
                {0.0f, 5.0f, 0.0f, 99.0f},  // degenerate vertical c0 -> must derive from c2
                {0.2f, 0.8f, 0.1f, 99.0f},
                {0.0f, 2.0f, 3.0f, 99.0f},
            };
            msae::decomp::cameractrl::orthonormalizeHorizontalBasis(basis);
            check(std::fabs(basis[0][0] - 1.0f) < 1e-5f && std::fabs(basis[0][1]) < 1e-5f &&
                      std::fabs(basis[1][1] - 1.0f) < 1e-5f &&
                      std::fabs(basis[2][2] - 1.0f) < 1e-5f &&
                      basis[0][3] == 0.0f && basis[1][3] == 0.0f && basis[2][3] == 0.0f,
                  "camctrl_orthonormalize", "vertical degenerate c0 recovers unit horizontal basis");
        }

        // 6. Live hook verification when MSAE_DECOMP_CAMERA_CTRL=1 (or MSAE_DECOMP_ALL=1)
        PS2Runtime runtime;
        runtime.memory().initialize();
        for (uint32_t addr : {0x2533D8u, 0x2533F8u, 0x253420u, 0x22F538u, 0x22F588u, 0x22F598u,
                              0x121E58u, 0x121748u, 0x126880u, 0x126908u, 0x126A28u, 0x11D540u, 0x11F8D0u})
        {
            runtime.registerFunction(addr, camctrl_test::stubNoop);
        }
        msae::decomp::cameractrl::installHooks(runtime);
        if (msae::decomp::cameractrl::isEnabled())
        {
            uint8_t *rdram = runtime.memory().getRDRAM();
            constexpr uint32_t kCamArr = 0x001B0000u;
            constexpr uint32_t kListenerArr = 0x001B2000u;
            constexpr uint32_t kCtrl = 0x001B3000u;
            msae::decomp::writeU32(rdram, 0x32D540u, kCamArr);
            msae::decomp::writeU32(rdram, 0x330658u, kListenerArr);
            msae::decomp::writeS32(rdram, 0x327638u, 0);
            msae::decomp::writeF32(rdram, 0x32D4ACu, 0.5f); // dt = 0.5 -> invDt = 2.0

            // 0x121E58 selects cam[1] -> kCamArr + 0xF0
            {
                R5900Context ctx{};
                msae::decomp::setRegU32(&ctx, 4, 1u);
                msae::decomp::callGuestAddress(0x121E58u, rdram, &ctx, &runtime);
                check(msae::decomp::readU32(rdram, 0x32C4E0u) == kCamArr + 0xF0u &&
                          msae::decomp::readU32(rdram, 0x32C4D8u) == kCamArr + 0xF0u &&
                          msae::decomp::readS32(rdram, 0x327640u) == 1 &&
                          (msae::decomp::readU16(rdram, 0x32C510u) & 2u) != 0u,
                      "camctrl_121E58_live", "selects active/cull camera by index and sets dirty bit");
            }
            // 0x121748 copies world matrix and computes velocity
            {
                const uint32_t cam = kCamArr + 0xF0u;
                msae::decomp::writeF32(rdram, cam + 0x70u, 10.0f);
                msae::decomp::writeF32(rdram, cam + 0x74u, 4.0f);
                msae::decomp::writeF32(rdram, cam + 0x78u, -2.0f);
                msae::decomp::writeF32(rdram, kCtrl + 0x00u, 6.0f);
                msae::decomp::writeF32(rdram, kCtrl + 0x04u, 2.0f);
                msae::decomp::writeF32(rdram, kCtrl + 0x08u, -2.0f);
                msae::decomp::writeU16(rdram, kCtrl + 0x10u, 1u);
                msae::decomp::writeU16(rdram, kCtrl + 0x12u, 1u);

                R5900Context ctx{};
                msae::decomp::setRegU32(&ctx, 4, kCtrl);
                msae::decomp::callGuestAddress(0x121748u, rdram, &ctx, &runtime);
                check(std::fabs(msae::decomp::readF32(rdram, kListenerArr + 0x40u) - 8.0f) < 1e-5f &&
                          std::fabs(msae::decomp::readF32(rdram, kListenerArr + 0x44u) - 4.0f) < 1e-5f &&
                          std::fabs(msae::decomp::readF32(rdram, kCtrl + 0x00u) - 10.0f) < 1e-5f,
                      "camctrl_121748_live", "computes camera listener velocity and updates prevPos");
            }
        }
    }

    // =========================================================================
    // G9: Scene Light-Rig & Material Metadata (0x24D800, 0x24DA18, 0x24E2F8, 0x2817E8, 0x2822E0)
    // =========================================================================
    void testLightingModule()
    {
        // Pure helpers
        {
            float amb[4] = {};
            msae::decomp::lighting::unpackRgba8ToHalfFloat4(0x80402010u, amb);
            check(amb[0] == 8.0f && amb[1] == 16.0f && amb[2] == 32.0f && amb[3] == 64.0f,
                  "lighting_unpack_half", "RGBA8 unpacked to float * 0.5");

            const float rot90Z[3][4] = {
                {0.0f, 1.0f, 0.0f, 0.0f},
                {-1.0f, 0.0f, 0.0f, 0.0f},
                {0.0f, 0.0f, 1.0f, 0.0f},
            };
            const float inDir[4] = {2.0f, 0.0f, 0.0f, 0.0f};
            float outDir[4] = {};
            msae::decomp::lighting::rotateAndNormalizeDir4(rot90Z, inDir, outDir);
            check(std::fabs(outDir[0]) < 1e-5f && std::fabs(outDir[1] - 1.0f) < 1e-5f &&
                      std::fabs(outDir[2]) < 1e-5f && std::fabs(outDir[3]) < 1e-5f,
                  "lighting_rotate_norm4", "3x3 rotation + 4D unit normalize");

            check(msae::decomp::lighting::applyFogAlphaToColor(0x11223344u, 1u, 0x7Fu) == 0x7F223344u &&
                      msae::decomp::lighting::applyFogAlphaToColor(0x11223344u, 0u, 0x7Fu) == 0xFF223344u,
                  "lighting_fog_alpha", "fog override replaces alpha or forces 0xFF");
        }

        PS2Runtime runtime;
        runtime.memory().initialize();
        for (uint32_t addr : {0x24D800u, 0x24DA18u, 0x24E2F8u, 0x2817E8u, 0x2822E0u})
        {
            runtime.registerFunction(addr, camctrl_test::stubNoop);
        }
        msae::decomp::lighting::installHooks(runtime);
        if (msae::decomp::lighting::isEnabled())
        {
            uint8_t *rdram = runtime.memory().getRDRAM();
            constexpr uint32_t kGsCtx = 0x001C0000u;
            constexpr uint32_t kEnv = 0x001C1000u;
            constexpr uint32_t kMat = 0x001C2000u;
            constexpr uint32_t kVif = 0x001C3000u;
            msae::decomp::writeU32(rdram, 0x32C1E8u, kGsCtx);
            msae::decomp::writeU8(rdram, kGsCtx + 0x460u, 1u);
            msae::decomp::writeU32(rdram, kGsCtx + 0x4DCu, 0xFF000000u);

            // Populate 3 lights: slot 0 dir, slot 1 point (atten.z = 5.0), slot 2 dir (sun!)
            msae::decomp::writeU32(rdram, kEnv + 0x1D0u, 0xFF604020u); // ambient
            msae::decomp::writeU32(rdram, kEnv + 0x1D4u, 3u);          // light count
            msae::decomp::writeU32(rdram, kEnv + 0x8Cu, 0u);           // no extra rotation
            // Slot 0: directional
            msae::decomp::writeF32(rdram, kEnv + 0xD0u + 0x00u, 1.0f);
            msae::decomp::writeU32(rdram, kEnv + 0x110u, 0x00102030u);
            msae::decomp::writeU32(rdram, kEnv + 0x130u, 0u);
            // Slot 1: point
            msae::decomp::writeF32(rdram, kEnv + 0xD0u + 0x80u + 0x10u, 12.0f);
            msae::decomp::writeF32(rdram, kEnv + 0xD0u + 0xC0u + 0x18u, 5.0f); // atten.z
            msae::decomp::writeU32(rdram, kEnv + 0x114u, 0x00405060u);
            msae::decomp::writeU32(rdram, kEnv + 0x134u, 1u);
            // Slot 2: directional sun
            msae::decomp::writeF32(rdram, kEnv + 0xD0u + 0x20u, 0.0f);
            msae::decomp::writeF32(rdram, kEnv + 0xD0u + 0x24u, -1.0f);
            msae::decomp::writeF32(rdram, kEnv + 0xD0u + 0x28u, 0.0f);
            msae::decomp::writeU32(rdram, kEnv + 0x118u, 0x00A0B0C0u);
            msae::decomp::writeU32(rdram, kEnv + 0x138u, 0u);

            {
                R5900Context ctx{};
                msae::decomp::setRegU32(&ctx, 4, kEnv);
                msae::decomp::callGuestAddress(0x24DA18u, rdram, &ctx, &runtime);

                const auto &snap = msae::decomp::lighting::currentSnapshot();
                check(snap.valid &&
                          std::fabs(snap.sunDirection[1] - 1.0f) < 1e-5f &&
                          std::fabs(msae::decomp::readF32(rdram, 0x330894u) - 1.0f) < 1e-5f &&
                          snap.point.active && std::fabs(snap.point.position[0] - 12.0f) < 1e-5f &&
                          snap.ambientRgba8 == 0xFF604020u &&
                          msae::decomp::readU8(rdram, kEnv + 0x87u) == 0u,
                      "lighting_24DA18_live", "populates sunDir, transposed dir lights, point light, and snapshot");
            }
            // 0x24E2F8 material bind toggles FRAME_1 FBMSK
            {
                msae::decomp::writeU32(rdram, 0x32C314u, 0u);
                msae::decomp::writeU8(rdram, kMat + 0x28u, 0x80u);
                R5900Context ctx{};
                msae::decomp::setRegU32(&ctx, 4, kMat);
                msae::decomp::setRegU32(&ctx, 5, 1u);
                msae::decomp::callGuestAddress(0x24E2F8u, rdram, &ctx, &runtime);
                check(msae::decomp::readU32(rdram, 0x32C308u) == kMat &&
                          msae::decomp::readU32(rdram, kGsCtx + 0x4DCu) == 0u &&
                          (msae::decomp::readU32(rdram, kGsCtx + 0x458u) & 0x00400000u) != 0u,
                      "lighting_24E2F8_live", "binds material and updates FRAME_1 FBMSK");
            }
            // 0x2822E0 VIF1 packet builder (1-pass with lights dirty)
            {
                msae::decomp::writeU8(rdram, kGsCtx + 0x4D5u, 0u);
                msae::decomp::writeU16(rdram, kGsCtx + 0x45Cu, 0x0080u);
                R5900Context ctx{};
                msae::decomp::setRegU32(&ctx, 4, kGsCtx);
                msae::decomp::setRegU32(&ctx, 5, kVif);
                msae::decomp::setRegU32(&ctx, 6, 0x10u);
                msae::decomp::callGuestAddress(0x2822E0u, rdram, &ctx, &runtime);
                const uint32_t endPtr = getRegU32(&ctx, 2);
                // Aligned kVif: 8B pad + 8B STCYCL/UNPACK + 0xB0 lights + 8B pad + 8B STCYCL/UNPACK + 0x60 mat = 0x130
                check(endPtr == kVif + 0x130u &&
                          msae::decomp::readU32(rdram, kVif + 0x08u) == 0x01000404u &&
                          msae::decomp::readU32(rdram, kVif + 0x0Cu) == 0x6C0B002Du &&
                          (msae::decomp::readU16(rdram, kGsCtx + 0x45Cu) & 0x0080u) == 0u,
                      "lighting_2822E0_live", "emits exact STCYCL+UNPACK headers and clears dirty bits");
            }
        }
    }

    // =========================================================================
    // G10: PS2 Vehicle Blob-Shadow Pass (0x158E98, 0x1794C0)
    // =========================================================================
    namespace shadow_test
    {
        uint32_t g_groundResAddr = 0u;
        uint32_t g_submitCalls = 0u;
        uint32_t g_submitCount = 0u;
        uint32_t g_projectCalls = 0u;
        uint32_t g_gsStateCalls = 0u;

        void stubNoop(uint8_t *, R5900Context *ctx, PS2Runtime *) { msae::decomp::finishHookReturn(ctx); }
        void stubGsState(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            ++g_gsStateCalls;
            msae::decomp::finishHookReturn(ctx);
        }
        void stubGroundQuery(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            setReturnU32(ctx, g_groundResAddr);
            msae::decomp::finishHookReturn(ctx);
        }
        void stubVisible(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            setReturnU32(ctx, 1u);
            msae::decomp::finishHookReturn(ctx);
        }
        void stubProject(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
        {
            ++g_projectCalls;
            const uint32_t outCountAddr = getRegU32(ctx, 8);
            msae::decomp::writeU32(rdram, outCountAddr, 12u);
            msae::decomp::finishHookReturn(ctx);
        }
        void stubSubmit(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            ++g_submitCalls;
            g_submitCount = getRegU32(ctx, 6);
            msae::decomp::finishHookReturn(ctx);
        }
    }

    void testShadowsModule()
    {
        // Pure helpers
        {
            const float aFlat = msae::decomp::shadows::computeBlobShadowAlpha(0.0f, 1.0f, false, 4, 0.0f, 1e30f);
            const float aTilted = msae::decomp::shadows::computeBlobShadowAlpha(0.0f, 0.25f, false, 4, 0.0f, 1e30f);
            const float aAir = msae::decomp::shadows::computeBlobShadowAlpha(0.0f, 1.0f, true, 4, 1.5f, 1e30f);
            const float aHigh = msae::decomp::shadows::computeBlobShadowAlpha(0.0f, 1.0f, true, 4, 2.5f, 1e30f);
            check(std::fabs(aFlat - 0.8f) < 1e-5f &&
                      std::fabs(aTilted - 0.4f) < 1e-5f &&
                      std::fabs(aAir - 0.4f) < 1e-5f &&
                      std::fabs(aHigh - 0.0f) < 1e-5f,
                  "shadows_alpha_fade", "base 0.8, tilt fade, and airborne 1m..2m fade");

            const float pos[3] = {10.0f, 2.0f, 20.0f};
            const float rawFwd[2] = {0.0f, 2.0f}; // unnormalized length 2 along +Z
            float org[4] = {}, uv[4] = {};
            msae::decomp::shadows::buildBlobShadowProjection(pos, rawFwd, 0.5f, 0.25f, 0.5f, org, uv);
            // org.z = 20 + 2*0.5 = 21; dir=(0,0,1), side=(-1,0,0) -> uv=(-0.5, 0, 0, -0.25)
            check(std::fabs(org[0] - 10.0f) < 1e-5f && std::fabs(org[2] - 21.0f) < 1e-5f &&
                      std::fabs(uv[0] + 0.5f) < 1e-5f && std::fabs(uv[3] + 0.25f) < 1e-5f,
                  "shadows_projection", "un-normalized forward offset + normalized 2D UV basis");

            const float verts[2][4] = {{1.0f, 2.0f, 3.0f, 0.0f}, {-4.0f, 5.0f, -6.0f, 0.0f}};
            float bMin[3] = {}, bMax[3] = {};
            msae::decomp::shadows::accumulateShadowBoundsExact(verts, 2u, 1e30f, -1e30f, bMin, bMax);
            check(bMin[0] == -4.0f && bMax[1] == 5.0f && bMin[2] == -6.0f,
                  "shadows_bounds_exact", "1:1 guest AABB accumulation");
        }

        // Live pass hook test for 0x158E98 -> 0x1794C0
        PS2Runtime runtime;
        runtime.memory().initialize();
        runtime.registerFunction(0x158E98u, shadow_test::stubNoop);
        runtime.registerFunction(0x1794C0u, shadow_test::stubNoop);
        runtime.registerFunction(0x253368u, shadow_test::stubNoop);
        runtime.registerFunction(0x251A40u, shadow_test::stubGsState);
        runtime.registerFunction(0x106CA0u, shadow_test::stubNoop);
        runtime.registerFunction(0x269F48u, shadow_test::stubGroundQuery);
        runtime.registerFunction(0x2537D8u, shadow_test::stubVisible);
        runtime.registerFunction(0x2507A8u, shadow_test::stubProject);
        runtime.registerFunction(0x253E90u, shadow_test::stubNoop);
        runtime.registerFunction(0x253E38u, shadow_test::stubNoop);
        runtime.registerFunction(0x24E2F8u, shadow_test::stubNoop);
        runtime.registerFunction(0x2460B0u, shadow_test::stubSubmit);

        msae::decomp::shadows::installHooks(runtime);
        if (msae::decomp::shadows::isEnabled())
        {
            uint8_t *rdram = runtime.memory().getRDRAM();
            constexpr uint32_t kMgr = 0x001D0000u;
            constexpr uint32_t kList = 0x001D0100u;
            constexpr uint32_t kEntry = 0x001D0200u;
            constexpr uint32_t kNode = 0x001D0300u;
            constexpr uint32_t kVeh = 0x001D1000u;
            constexpr uint32_t kModel = 0x001D2000u;
            constexpr uint32_t kParams = 0x001D2500u;
            constexpr uint32_t kPlayer = 0x001D2800u;
            constexpr uint32_t kCam = 0x001D2900u;
            constexpr uint32_t kGround = 0x001D3000u;
            constexpr uint32_t kTris = 0x001D3100u;

            msae::decomp::writeU32(rdram, 0x32C1E0u, 77u); // frameCounter
            msae::decomp::writeU32(rdram, 0x32C4E0u, kCam);
            msae::decomp::writeF32(rdram, 0x328764u, 3.40282347e38f);
            msae::decomp::writeF32(rdram, 0x328768u, -3.40282347e38f);

            msae::decomp::writeU32(rdram, kMgr + 0x08u, 1u);
            msae::decomp::writeU32(rdram, kMgr + 0x0Cu, kList);
            msae::decomp::writeU32(rdram, kList, kEntry);
            msae::decomp::writeU32(rdram, kEntry + 0x20u, kNode);
            msae::decomp::writeU32(rdram, kNode + 0x20u, kVeh);
            msae::decomp::writeU32(rdram, kNode + 0x28u, kModel);
            msae::decomp::writeU16(rdram, kModel + 0xC4u, 10u);
            msae::decomp::writeU16(rdram, kModel + 0xC6u, 1u);
            msae::decomp::writeU32(rdram, kModel + 0x384u, 0x001D2A00u); // shadowMat
            msae::decomp::writeU32(rdram, kModel + 0xD0u, kParams - 0x94u);
            msae::decomp::writeF32(rdram, kParams + 0x04u, 0.5f);
            msae::decomp::writeF32(rdram, kParams + 0x08u, 0.25f);
            msae::decomp::writeF32(rdram, kParams + 0x0Cu, 0.0f);

            msae::decomp::writeU32(rdram, kVeh + 0x178u, 0u);
            msae::decomp::writeU32(rdram, kVeh + 0x1A8u, 4u);
            msae::decomp::writeF32(rdram, kVeh + 0x88u, 1.0f);
            msae::decomp::writeF32(rdram, kVeh + 0x94u, 1.0f);
            msae::decomp::writeU32(rdram, kVeh + 0xC74u, kPlayer);
            msae::decomp::writeU32(rdram, kPlayer + 0x2Cu, 2u); // player bit
            msae::decomp::writeU32(rdram, kVeh + 0xCA0u, 0u);  // uncached
            msae::decomp::writeU32(rdram, kVeh + 0xCA8u, 0x001D4000u);

            msae::decomp::writeU32(rdram, kGround + 0x08u, kTris);
            msae::decomp::writeU32(rdram, kGround + 0x0Cu, 1u);
            shadow_test::g_groundResAddr = kGround;
            shadow_test::g_submitCalls = 0u;
            shadow_test::g_projectCalls = 0u;
            shadow_test::g_gsStateCalls = 0u;

            R5900Context ctx{};
            msae::decomp::setRegU32(&ctx, 29, 0x01F00000u);
            msae::decomp::setRegU32(&ctx, 4, kMgr);
            msae::decomp::callGuestAddress(0x158E98u, rdram, &ctx, &runtime);

            const auto &snap = msae::decomp::shadows::lastPassSnapshot();
            check(shadow_test::g_gsStateCalls == 2u &&
                      shadow_test::g_projectCalls == 1u &&
                      shadow_test::g_submitCalls == 1u &&
                      shadow_test::g_submitCount == 12u &&
                      msae::decomp::readU32(rdram, kVeh + 0xCA0u) == 77u &&
                      snap.submittedCount == 1u &&
                      snap.entries[0].submittedVertCount == 12u,
                  "shadows_158E98_live", "projects ground tris, submits blob shadow, and records snapshot");
        }
        }

        void testCameraEnhancementsModule()
        {
            auto approx = [](float a, float b, float tol) -> bool {
                return std::fabs(a - b) <= tol;
            };
            const float alpha30 = msae::decomp::cameractrl::computeExpSmoothingFactor(0.30f, 1.0f / 30.0f);
            check(approx(alpha30, 0.30f, 1e-4f), "cam_exp_smooth_30hz", "matches 0.30 at 30 Hz");

            const float alpha120 = msae::decomp::cameractrl::computeExpSmoothingFactor(0.30f, 1.0f / 120.0f);
            const float fourSteps120 = 1.0f - std::pow(1.0f - alpha120, 4.0f);
            check(approx(fourSteps120, 0.30f, 1e-4f), "cam_exp_smooth_120hz", "4 steps at 120 Hz match 1 step at 30 Hz");

            // FOV smoothing parity at 30 Hz vs 120 Hz
            float fov30 = 1.0f;
            fov30 = msae::decomp::cameractrl::stepSmoothedFovRadSmooth(fov30, 1.4f, 40.0f, 1.0f / 30.0f);
            float fov120 = 1.0f;
            for (int i = 0; i < 4; ++i)
                fov120 = msae::decomp::cameractrl::stepSmoothedFovRadSmooth(fov120, 1.4f, 40.0f, 1.0f / 120.0f);
            check(approx(fov30, fov120, 1e-4f), "cam_fov_smooth_parity", "120 Hz FOV smoothing matches 30 Hz");

            // Shake smoothing scales by shakeScale and keeps frequency invariant across 30/120 Hz
            float ox1 = 0.0f, oy1 = 0.0f, ca1 = 0.0f, ta1 = 1.0f;
            float ph1[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            const float freqs[4] = {0.5f, 0.4f, 0.25f, 0.2f};
            msae::decomp::cameractrl::tickCameraShakeSmooth(ox1, oy1, ca1, ta1, ph1, freqs, 0.0f, 1.0f, 1.0f / 30.0f, 0.5f);
            float ox2 = 0.0f, oy2 = 0.0f, ca2 = 0.0f, ta2 = 1.0f;
            float ph2[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            for (int i = 0; i < 4; ++i)
                msae::decomp::cameractrl::tickCameraShakeSmooth(ox2, oy2, ca2, ta2, ph2, freqs, 0.0f, 1.0f, 1.0f / 120.0f, 0.5f);
            check(approx(ph1[0], ph2[0], 1e-4f) && approx(ca1, ca2, 0.025f) && approx(ta1, ta2, 1e-4f),
                  "cam_shake_smooth_parity", "120 Hz shake phase/amp matches 30 Hz");

            // Smooth right-stick orbit: deadzone, deflection, pitch clamp, and auto-center
            float yaw = 0.0f, yv = 0.0f, pitch = 0.0f, pv = 0.0f, idle = 0.0f;
            msae::decomp::cameractrl::stepSmoothOrbitState(yaw, yv, pitch, pv, idle, 0.05f, -0.05f, 20.0f, 1.0f / 60.0f);
            check(approx(yaw, 0.0f, 1e-6f) && approx(pitch, 0.0f, 1e-6f),
                  "cam_orbit_deadzone", "ignores micro stick jitter inside deadzone");

            for (int i = 0; i < 60; ++i)
                msae::decomp::cameractrl::stepSmoothOrbitState(yaw, yv, pitch, pv, idle, 1.0f, 1.0f, 20.0f, 1.0f / 60.0f);
            check(yaw > 0.5f && pitch <= 0.4801f && pitch > 0.2f,
                  "cam_orbit_deflect_clamp", "rotates smoothly and clamps pitch");

            const float peakYaw = yaw;
            for (int i = 0; i < 180; ++i)
                msae::decomp::cameractrl::stepSmoothOrbitState(yaw, yv, pitch, pv, idle, 0.0f, 0.0f, 20.0f, 1.0f / 60.0f);
            check(std::fabs(yaw) < peakYaw * 0.25f,
                  "cam_orbit_autocenter", "auto-centers smoothly after idle while moving");

            // Close-range FOV return must not have a sudden speed-threshold cliff around 20 m/s
            const float stepBelow20 = msae::decomp::cameractrl::stepSmoothedFovRadSmooth(1.30f, 0.90f, 19.9f, 1.0f / 60.0f) - 1.30f;
            const float stepAbove20 = msae::decomp::cameractrl::stepSmoothedFovRadSmooth(1.30f, 0.90f, 20.1f, 1.0f / 60.0f) - 1.30f;
            check(std::fabs(stepBelow20 - stepAbove20) < 0.001f,
                  "cam_fov_no_sudden_snap", "FOV return rate transitions smoothly across 20 m/s without a cliff");

            // Large sudden FOV drop at rest is slew-limited smoothly (< 0.02 rad per 30 Hz step)
            const float slewStep = std::fabs(msae::decomp::cameractrl::stepSmoothedFovRadSmooth(1.45f, 0.85f, 0.0f, 1.0f / 30.0f) - 1.45f);
            check(slewStep > 0.005f && slewStep < 0.02f,
                  "cam_fov_slew_cap", "large FOV drop is slew-limited smoothly");

            // Close-range clearance cushion is zero >= 3.0m and smoothly increases below 3.0m
            const float p30 = msae::decomp::cameractrl::computeSmoothCloseClearancePush(3.0f);
            const float p26 = msae::decomp::cameractrl::computeSmoothCloseClearancePush(2.6f);
            const float p22 = msae::decomp::cameractrl::computeSmoothCloseClearancePush(2.2f);
            const float p18 = msae::decomp::cameractrl::computeSmoothCloseClearancePush(1.8f);
            check(approx(p30, 0.0f, 1e-6f) && p26 > 0.0f && p22 > p26 && p18 > p22,
                  "cam_close_clearance_smooth", "close-range clearance push ramps smoothly without 2.5m kink");

            // External camera FOV change glides smoothly instead of snapping in 1 frame
            const float extNext = msae::decomp::cameractrl::smoothExternalFovTransition(1.30f, 0.85f, 1.0f / 60.0f);
            check(extNext < 1.30f && (1.30f - extNext) < 0.01f,
                  "cam_external_fov_smooth", "external FOV reset glides smoothly per frame");

            // Dynamic minimum-distance close clearance push
            const float mdFar = msae::decomp::cameractrl::computeSmoothCloseClearancePushForMinDist(4.3f, 3.6f);
            const float mdMid = msae::decomp::cameractrl::computeSmoothCloseClearancePushForMinDist(3.8f, 3.6f);
            const float mdClose1 = msae::decomp::cameractrl::computeSmoothCloseClearancePushForMinDist(2.5f, 3.6f);
            const float mdClose2 = msae::decomp::cameractrl::computeSmoothCloseClearancePushForMinDist(1.5f, 3.6f);
            check(approx(mdFar, 0.0f, 1e-6f) && mdMid > 0.0f &&
                      (2.5f + mdClose1) >= 3.6f && (1.5f + mdClose2) >= 3.6f && mdClose2 > mdClose1,
                  "cam_min_dist_clearance", "close-range clearance push enforces dynamic minDist without kink");

            // Collision pull-in is immediate and bounded by maxPullLen; release is slew-limited on both hit-jump and miss
            const float pullIn = msae::decomp::cameractrl::stepSmoothCollisionPull(0.5f, 4.0f, 2.5f, 1.0f / 60.0f);
            check(approx(pullIn, 2.5f, 1e-6f),
                  "cam_pull_in_bounded", "collision pull-in clamps to maxPullLen");

            const float rel60 = msae::decomp::cameractrl::stepSmoothCollisionPull(2.5f, 0.1f, 3.0f, 1.0f / 60.0f);
            const float rel120 = msae::decomp::cameractrl::stepSmoothCollisionPull(2.5f, 0.0f, 3.0f, 1.0f / 120.0f);
            check((2.5f - rel60) > 0.0f && (2.5f - rel60) <= (3.2f / 60.0f + 1e-5f) &&
                      (2.5f - rel120) > 0.0f && (2.5f - rel120) <= (3.2f / 120.0f + 1e-5f),
                  "cam_pull_release_slew", "collision pull release never snaps in 1 frame");

            float pullDecay = 2.5f;
            for (int i = 0; i < 60; ++i)
                pullDecay = msae::decomp::cameractrl::stepSmoothCollisionPull(pullDecay, 0.0f, 3.0f, 1.0f / 60.0f);
            check(pullDecay > 0.0f && pullDecay < 0.6f,
                  "cam_pull_release_converge", "collision pull decays smoothly over ~1s");

            // Outward chase-distance recovery is slew-limited at 60 Hz / 120 Hz and converges smoothly
            const float rec60 = msae::decomp::cameractrl::stepSmoothChaseDistRecovery(3.4f, 5.5f, 1.0f / 60.0f);
            const float rec120 = msae::decomp::cameractrl::stepSmoothChaseDistRecovery(3.4f, 5.5f, 1.0f / 120.0f);
            check((rec60 - 3.4f) > 0.0f && (rec60 - 3.4f) <= (4.0f / 60.0f + 1e-5f) &&
                      (rec120 - 3.4f) > 0.0f && (rec120 - 3.4f) <= (4.0f / 120.0f + 1e-5f),
                  "cam_chase_dist_recovery_slew", "outward chase-distance recovery never snaps in 1 frame");

            float recConv = 3.4f;
            for (int i = 0; i < 60; ++i)
                recConv = msae::decomp::cameractrl::stepSmoothChaseDistRecovery(recConv, 5.5f, 1.0f / 60.0f);
            check(recConv > 5.0f && recConv <= 5.5f,
                  "cam_chase_dist_recovery_converge", "outward chase-distance recovery converges smoothly over ~1s");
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
    testRuntimeHooksAndScheduler();
    testSoundBankModule();
    testVehicleSkinModule();
    testFramePacingModule();
    testCameraCtrlModule();
    testLightingModule();
    testShadowsModule();
    testCameraEnhancementsModule();

    if (g_failures == 0)
    {
        std::printf("[PASS] all msae decomp unit tests passed (0 failures)\n");
        return 0;
    }
    std::fprintf(stderr, "[FAIL] msae decomp unit tests had %d failure(s)\n", g_failures);
    return 1;
}
