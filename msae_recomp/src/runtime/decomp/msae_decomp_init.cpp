#include "msae_decomp_init.h"

#include "msae_audio_3d.h"
#include "msae_camera.h"
#include "msae_camera_ctrl.h"
#include "msae_collision.h"
#include "msae_culling.h"
#include "msae_decomp_common.h"
#include "msae_frame_pacing.h"
#include "msae_lighting.h"
#include "msae_menu_ui.h"
#include "msae_music_stream.h"
#include "msae_postfx.h"
#include "msae_render_buckets.h"
#include "msae_reverb.h"
#include "msae_shadows.h"
#include "msae_sound_bank.h"
#include "msae_vehicle_skin.h"
#include "msae_voice_mixer.h"

#include <cstdio>
#include <cstdlib>

namespace msae::decomp
{
    void installAllHooks(PS2Runtime &runtime)
    {
        const bool cam = camera::isEnabled();
        const bool camCtrl = cameractrl::isEnabled();
        const bool cull = culling::isEnabled();
        const bool col = collision::isEnabled();
        const bool bkt = buckets::isEnabled();
        const bool lgt = lighting::isEnabled();
        const bool shd = shadows::isEnabled();
        const bool pfx = postfx::isEnabled();
        const bool mus = music::isEnabled();
        const bool a3d = audio3d::isEnabled();
        const bool vox = voices::isEnabled();
        const bool rev = reverb::isEnabled();
        const bool sbk = soundbank::isEnabled();
        const bool vsk = vehskin::isEnabled();
        const bool fpc = framepacing::isEnabled();
        const bool mui = menuui::isEnabled();

        if (!cam && !camCtrl && !cull && !col && !bkt && !lgt && !shd && !pfx && !mus && !a3d && !vox && !rev && !sbk && !vsk && !fpc && !mui)
            return;

        camera::installHooks(runtime);
        cameractrl::installHooks(runtime);
        culling::installHooks(runtime);
        collision::installHooks(runtime);
        buckets::installHooks(runtime);
        lighting::installHooks(runtime);
        shadows::installHooks(runtime);
        postfx::installHooks(runtime);
        music::installHooks(runtime);
        audio3d::installHooks(runtime);
        voices::installHooks(runtime);
        reverb::installHooks(runtime);
        soundbank::installHooks(runtime);
        vehskin::installHooks(runtime);
        framepacing::installHooks(runtime);
        menuui::installHooks(runtime);

        if (diffVerifyEnabled())
        {
            std::atexit(reportDiffSummaryAtExit);
        }

        std::fprintf(stderr,
                     "[msae][decomp] hooks active: camera=%d camctrl=%d culling=%d collision=%d buckets=%d lighting=%d shadows=%d postfx=%d "
                     "music=%d audio3d=%d voices=%d reverb=%d soundbank=%d vehskin=%d framepacing=%d menuui=%d diff=%d "
                     "(fovScale=%.2f fovDeg=%.1f aspect=%.3f drawDist=%.2f expBias=%.2f bloom=%.2f aniso=%d motionBlur=%d)\n",
                     cam ? 1 : 0, camCtrl ? 1 : 0, cull ? 1 : 0, col ? 1 : 0, bkt ? 1 : 0, lgt ? 1 : 0, shd ? 1 : 0, pfx ? 1 : 0,
                     mus ? 1 : 0, a3d ? 1 : 0, vox ? 1 : 0, rev ? 1 : 0,
                     sbk ? 1 : 0, vsk ? 1 : 0, fpc ? 1 : 0, mui ? 1 : 0,
                     diffVerifyEnabled() ? 1 : 0,
                     configuredFovScale(),
                     configuredFovDeg(),
                     configuredCustomAspect(),
                     configuredDrawDistScale(),
                     configuredExposureBias(),
                     configuredBloomScale(),
                     configuredAnisoLevel(),
                     configuredMotionBlurEnabled() ? 1 : 0);
    }
} // namespace msae::decomp
