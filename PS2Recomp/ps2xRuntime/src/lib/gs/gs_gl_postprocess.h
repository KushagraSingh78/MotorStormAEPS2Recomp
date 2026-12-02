#pragma once

#include "external/glad.h"

namespace msae_gs
{
    enum class AaMode
    {
        Off = 0,
        Smaa2x = 1,
        Smaa3x = 2,
        Smaa4x = 3
    };

    enum class FsrMode
    {
        Off = 0,
        EasuRcas = 1,
        RcasOnly = 2
    };

    // Post-processing pipeline executed on the OpenGL RenderThread:
    //   Scene Render (sceneFbo) -> SMAA (2x/3x/4x) -> FSR 1.0 EASU -> FSR 1.0 RCAS -> FBO 0
    //
    // SMAA quality level mapping:
    //   - SMAA 2x (MSAE_AA_MODE=smaa2x):
    //       SMAA High (threshold=0.08, maxSearchSteps=16, maxSearchStepsDiag=8, cornerRounding=25)
    //       single 3-pass resolve at internal scene resolution.
    //   - SMAA 3x (MSAE_AA_MODE=smaa3x):
    //       SMAA Ultra (threshold=0.05, maxSearchSteps=32, maxSearchStepsDiag=16, cornerRounding=25)
    //       on a 1.5x supersampled intermediate buffer (capped at 3840x2160) for subpixel edge coverage.
    //   - SMAA 4x (MSAE_AA_MODE=smaa4x):
    //       SMAA Ultra (threshold=0.04, maxSearchSteps=32, maxSearchStepsDiag=16, cornerRounding=25)
    //       on a 1.5x supersampled buffer followed by a second refinement SMAA pass for 4x-equivalent smoothness.
    class GlPostProcessPipeline
    {
    public:
        void init();
        void shutdown();

        bool isEnabled() const noexcept;
        AaMode aaMode() const noexcept { return m_aaMode; }
        FsrMode fsrMode() const noexcept { return m_fsrMode; }
        float fsrSharpness() const noexcept { return m_fsrSharpness; }

        // Ensures sceneFbo is sized to (srcW x srcH), binds it, and sets glViewport(0, 0, srcW, srcH).
        // Returns the FBO handle (or 0 if post-processing is disabled / fallback).
        GLuint beginSceneCapture(int srcW, int srcH);

        // Runs SMAA -> FSR 1.0 EASU -> FSR 1.0 RCAS and writes the final image into FBO 0
        // at viewport (vpX, vpY, dstW, dstH). Restores FBO 0 binding when complete.
        void executeAndPresent(GLuint emptyVao, int srcW, int srcH, int vpX, int vpY, int dstW, int dstH);

    private:
        struct RenderTarget
        {
            GLuint fbo = 0u;
            GLuint tex = 0u;
            int width = 0;
            int height = 0;
            GLenum internalFormat = GL_RGBA8;
        };

        bool ensureTarget(RenderTarget &rt, int width, int height, GLenum preferredFormat, GLenum fallbackFormat, GLint filter);
        void destroyTarget(RenderTarget &rt);
        void createSmaaLuts();
        void compilePrograms();

        void runSmaaPass(GLuint emptyVao,
                         GLuint inputTex,
                         int width,
                         int height,
                         RenderTarget &outTarget,
                         float threshold,
                         int maxSearchSteps,
                         int maxSearchStepsDiag,
                         float cornerRounding);

        void blitToOutput(GLuint emptyVao, GLuint tex, int vpX, int vpY, int dstW, int dstH);

        AaMode m_aaMode = AaMode::Off;
        FsrMode m_fsrMode = FsrMode::Off;
        float m_fsrSharpness = 0.50f;

        bool m_initialized = false;
        bool m_smaaReady = false;
        bool m_easuReady = false;
        bool m_rcasReady = false;
        bool m_blitReady = false;

        GLuint m_areaTex = 0u;
        GLuint m_searchTex = 0u;

        GLuint m_smaaEdgeProg = 0u;
        GLuint m_smaaWeightProg = 0u;
        GLuint m_smaaBlendProg = 0u;
        GLuint m_easuProg = 0u;
        GLuint m_rcasProg = 0u;
        GLuint m_blitProg = 0u;

        // Uniform locations
        GLint m_locEdgeColor = -1;
        GLint m_locEdgeTexelSize = -1;
        GLint m_locEdgeThreshold = -1;

        GLint m_locWeightEdges = -1;
        GLint m_locWeightArea = -1;
        GLint m_locWeightSearch = -1;
        GLint m_locWeightTexelSize = -1;
        GLint m_locWeightMaxSteps = -1;
        GLint m_locWeightMaxStepsDiag = -1;
        GLint m_locWeightCornerRounding = -1;

        GLint m_locBlendColor = -1;
        GLint m_locBlendWeights = -1;
        GLint m_locBlendTexelSize = -1;

        GLint m_locEasuInput = -1;
        GLint m_locEasuInputSize = -1;
        GLint m_locEasuOutputSize = -1;
        GLint m_locEasuOutputSrgb = -1;

        GLint m_locRcasInput = -1;
        GLint m_locRcasInputSize = -1;
        GLint m_locRcasSharpness = -1;
        GLint m_locRcasInputIsLinear = -1;

        GLint m_locBlitTex = -1;

        RenderTarget m_sceneTarget;
        RenderTarget m_smaaSuperTarget;
        RenderTarget m_smaaEdgesTarget;
        RenderTarget m_smaaWeightsTarget;
        RenderTarget m_smaaOutTarget;
        RenderTarget m_smaaOut2Target;
        RenderTarget m_easuTarget;
    };
} // namespace msae_gs
