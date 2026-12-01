#include "msae_reverb.h"
#include "msae_decomp_common.h"

namespace msae::decomp::reverb
{
    namespace
    {
        PS2Runtime::RecompiledFunction g_orig132B48 = nullptr;

        uint32_t call1Arg(uint32_t addr, uint32_t a0, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            R5900Context sub = *ctx;
            setRegU32(&sub, 4, a0);
            callGuestAddress(addr, rdram, &sub, runtime);
            return getRegU32(&sub, 2);
        }

        // 0x132B48 (enclosing 0x132C04): Track surface & bit-6 tunnel/ice-cave reverb zone detector.
        void hook132B48(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t audioObj = getRegU32(ctx, 4);
            const uint32_t vehWrapper = getRegU32(ctx, 5);

            const uint32_t veh = readU32(rdram, vehWrapper + 0x20u);
            const int32_t rearIdx = readS32(rdram, veh + 0x1A8u) - 1;
            const uint32_t frontFlags = readU32(rdram, veh + 0x2C0u);
            const uint32_t rearFlags = readU32(rdram, veh + static_cast<uint32_t>(rearIdx) * 0x170u + 0x2C0u);

            const int32_t frontSurface = static_cast<int32_t>(frontFlags & 0xFu);
            const int32_t rearSurface = static_cast<int32_t>(rearFlags & 0xFu);

            uint32_t frontContact = 0u;
            {
                R5900Context sub = *ctx;
                setRegU32(&sub, 4, veh);
                setRegU32(&sub, 5, 0u);
                callGuestAddress(0x176840u, rdram, &sub, runtime);
                frontContact = getRegU32(&sub, 2);
            }

            uint32_t rearContact = 0u;
            {
                R5900Context sub = *ctx;
                setRegU32(&sub, 4, readU32(rdram, vehWrapper + 0x20u));
                setRegU32(&sub, 5, static_cast<uint32_t>(rearIdx));
                callGuestAddress(0x176840u, rdram, &sub, runtime);
                rearContact = getRegU32(&sub, 2);
            }

            if (readS16(rdram, audioObj + 4u) != 0)
            {
                setReturnS32(ctx, -1);
                finishHookReturn(ctx);
                return;
            }

            int32_t selectedSurface = -1;
            if (frontContact != 0u)
            {
                if (rearContact != 0u)
                    selectedSurface = (frontSurface < rearSurface) ? rearSurface : frontSurface;
                else
                    selectedSurface = frontSurface;
            }
            else if (rearContact != 0u)
            {
                selectedSurface = rearSurface;
            }

            // Bit 6 of either front or rear wheel flags activates tunnel/ice-cave reverb zone (1).
            const uint32_t reverbZone = detectReverbZoneFromWheelFlags(frontFlags, rearFlags);
            writeU32(rdram, 0x32C0E0u, reverbZone);

            writeU32(rdram, audioObj + 0x10u, isSpecialAudioSurface(selectedSurface) ? 1u : 0u);
            setReturnS32(ctx, static_cast<int32_t>(static_cast<int16_t>(selectedSurface)));
            finishHookReturn(ctx);
        }
    } // namespace

    bool isEnabled()
    {
        static const bool enabled = moduleToggleEnabled("MSAE_DECOMP_REVERB");
        return enabled;
    }

    uint32_t detectReverbZoneFromWheelFlags(uint32_t frontWheelFlags, uint32_t rearWheelFlags)
    {
        if (((frontWheelFlags >> 6) & 1u) != 0u || ((rearWheelFlags >> 6) & 1u) != 0u)
            return 1u;
        return 0u;
    }

    bool isSpecialAudioSurface(int32_t surfaceType)
    {
        return surfaceType == 4 || surfaceType == 5 || surfaceType == 7 || surfaceType == 9;
    }

    ReverbPreset selectReverbPreset(uint32_t targetZone)
    {
        if (targetZone == 0u)
            return ReverbPreset{5u, 0x0666u, 0x0666u, true}; // Open snow / outdoor (Hall)
        if (targetZone == 1u)
            return ReverbPreset{1u, 0x0CCCu, 0x0CCCu, true}; // Tunnel / ice cave (Room)
        return ReverbPreset{0u, 0u, 0u, false};
    }

    // 0x240C18..0x240CA8: SPU2 hardware reverb mode transition sequence.
    void applyReverbZoneTransition(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t curZone = readU32(rdram, 0x32C0E4u);
        const uint32_t targetZone = readU32(rdram, 0x32C0E0u);
        if (curZone == targetZone)
            return;

        const ReverbPreset preset = selectReverbPreset(targetZone);
        if (preset.valid)
        {
            call1Arg(0x2573C8u, 0u, rdram, ctx, runtime); // Disable reverb core 0
            call1Arg(0x257248u, 0u, rdram, ctx, runtime); // Clear reverb work area core 0
            {
                R5900Context sub = *ctx;
                setRegU32(&sub, 4, 0u);
                setRegU32(&sub, 5, preset.spu2Mode);
                setRegU32(&sub, 6, preset.depthL);
                setRegU32(&sub, 7, preset.depthR);
                setRegU32(&sub, 8, 0u);
                setRegU32(&sub, 9, 0u);
                callGuestAddress(0x2570D8u, rdram, &sub, runtime); // Set reverb attr
            }
            call1Arg(0x257380u, 0u, rdram, ctx, runtime); // Enable reverb core 0
        }
        writeU32(rdram, 0x32C0E4u, readU32(rdram, 0x32C0E0u));
    }

    void installHooks(PS2Runtime &runtime)
    {
        if (!isEnabled())
            return;

        g_orig132B48 = runtime.lookupFunction(0x132B48u);
        if (g_orig132B48)
            runtime.replaceFunction(0x132B48u, hook132B48);
    }
} // namespace msae::decomp::reverb
