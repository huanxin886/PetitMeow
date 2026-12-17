#ifndef PETIT_BRIDGE_PREVIEW_MEMC_H
#define PETIT_BRIDGE_PREVIEW_MEMC_H

#include <GLES3/gl3.h>
#include <cstdint>

namespace petit::preview {

// Pure GLES 3.0 low-resolution Coarse-to-Fine block-matching MEMC pipeline.
// All GPU resources are allocated lazily when OPTICAL_FLOW_60FPS is active and
// released immediately when disabled, detached, or degraded.
class PreviewMemcPipeline {
public:
    static constexpr int32_t kLumaFullW = 320;
    static constexpr int32_t kLumaFullH = 180;
    static constexpr int32_t kLumaHalfW = 160;
    static constexpr int32_t kLumaHalfH = 90;
    static constexpr int32_t kSceneDiffW = 16;
    static constexpr int32_t kSceneDiffH = 9;

    // Must be called with a valid GLES 3.0 context current.
    bool EnsureInitialized(bool colorBufferFloatSupported);

    // Releases all FBOs, textures, and shader programs. Must be called with GL context current.
    void Release();

    bool IsInitialized() const { return initialized_; }
    bool IsUsingFloatCoarseFlow() const { return using_float_coarse_flow_; }

    // Must be called whenever a new real frame overwrites a history texture slot or history is invalidated.
    void InvalidateFlowCache() {
        cached_flow_valid_ = false;
        cached_prev_tex_ = 0;
        cached_curr_tex_ = 0;
    }

    // Renders synthetic frame at phase alpha in (0, 1) from prevTex (T_{n-1}) and currTex (T_n)
    // to default framebuffer 0 at (surfaceWidth x surfaceHeight).
    // When reuseCachedFlow is true and (prevTex, currTex) matches the last computed flow pair,
    // Pass 1-2 optical flow estimation is skipped to cut multi-subframe GPU cost.
    bool RenderMidpoint(GLuint prevTex,
                        GLuint currTex,
                        int32_t surfaceWidth,
                        int32_t surfaceHeight,
                        float sceneCutThreshold,
                        float minConfidenceThreshold,
                        float alpha = 0.5f,
                        bool reuseCachedFlow = false);

private:
    bool BuildAllPrograms();
    bool AllocateFbos(bool tryFloatCoarseFlow);
    void DrawFullScreenQuad(GLuint program) const;

    bool initialized_ = false;
    bool init_failed_ = false;
    bool using_float_coarse_flow_ = false;
    bool cached_flow_valid_ = false;
    GLuint cached_prev_tex_ = 0;
    GLuint cached_curr_tex_ = 0;

    GLuint prog_luma_extract_ = 0;
    GLuint prog_luma_downsample_ = 0;
    GLuint prog_scene_diff_ = 0;
    GLuint prog_coarse_flow_ = 0;
    GLuint prog_fine_flow_ = 0;
    GLuint prog_synthesize_ = 0;

    GLuint luma_full_tex_[2] = {0, 0};
    GLuint luma_full_fbo_[2] = {0, 0};
    GLuint luma_half_tex_[2] = {0, 0};
    GLuint luma_half_fbo_[2] = {0, 0};
    GLuint scene_diff_tex_ = 0;
    GLuint scene_diff_fbo_ = 0;
    GLuint coarse_flow_tex_ = 0;
    GLuint coarse_flow_fbo_ = 0;
    GLuint fine_flow_tex_ = 0;
    GLuint fine_flow_fbo_ = 0;
};

}  // namespace petit::preview

#endif  // PETIT_BRIDGE_PREVIEW_MEMC_H
