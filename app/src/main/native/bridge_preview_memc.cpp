#include "bridge_preview_memc.h"

#include "bridge_internal.h"

#include <cstring>

namespace petit::preview {

namespace {

const char *kQuadVertexShader300 = R"(#version 300 es
layout(location = 0) in vec2 aPos;
layout(location = 1) in vec2 aUv;
out vec2 vUv;
void main() {
    gl_Position = vec4(aPos, 0.0, 1.0);
    vUv = aUv;
}
)";

// Pass 1A: RGB -> Rec.709 Luma (320x180 GL_R8)
const char *kLumaExtractFrag300 = R"(#version 300 es
precision mediump float;
uniform sampler2D uSrcTex;
in vec2 vUv;
out vec4 outColor;
void main() {
    vec3 rgb = texture(uSrcTex, vUv).rgb;
    float y = dot(rgb, vec3(0.2126, 0.7152, 0.0722));
    outColor = vec4(y, 0.0, 0.0, 1.0);
}
)";

// Pass 1B: 2x2 Box Downsample (320x180 -> 160x90 GL_R8)
const char *kLumaDownsampleFrag300 = R"(#version 300 es
precision mediump float;
uniform sampler2D uSrcLuma;
uniform vec2 uSrcTexel;
in vec2 vUv;
out vec4 outColor;
void main() {
    vec2 h = uSrcTexel * 0.5;
    float s = texture(uSrcLuma, vUv + vec2(-h.x, -h.y)).r
            + texture(uSrcLuma, vUv + vec2( h.x, -h.y)).r
            + texture(uSrcLuma, vUv + vec2(-h.x,  h.y)).r
            + texture(uSrcLuma, vUv + vec2( h.x,  h.y)).r;
    outColor = vec4(s * 0.25, 0.0, 0.0, 1.0);
}
)";

// Pass 1C: 16x9 Regional Mean Abs Diff for Global Scene-Cut Guard
const char *kSceneDiffFrag300 = R"(#version 300 es
precision mediump float;
uniform sampler2D uPrevHalf;
uniform sampler2D uCurrHalf;
uniform vec2 uCellStep;
in vec2 vUv;
out vec4 outColor;
void main() {
    float sum = 0.0;
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            vec2 p = clamp(vUv + vec2(float(dx), float(dy)) * uCellStep, vec2(0.002), vec2(0.998));
            sum += abs(texture(uCurrHalf, p).r - texture(uPrevHalf, p).r);
        }
    }
    outColor = vec4(sum / 9.0, 0.0, 0.0, 1.0);
}
)";

// Pass 2A: Coarse Block-Matching (160x90), searches [-4..4] stride 2 in half-res pixels.
// If uPacked8 == 1, packs flow into [0,1] RGBA8; otherwise writes raw pixel flow into RG16F.
const char *kCoarseFlowFrag300 = R"(#version 300 es
precision highp float;
uniform sampler2D uPrevHalf;
uniform sampler2D uCurrHalf;
uniform vec2 uTexel;
uniform int uPacked8;
in vec2 vUv;
out vec4 outFlow;

float PatchSad(vec2 baseUv, vec2 shiftPx) {
    float sad = 0.0;
    for (int oy = -1; oy <= 1; ++oy) {
        for (int ox = -1; ox <= 1; ++ox) {
            vec2 d = vec2(float(ox), float(oy)) * uTexel;
            float a = texture(uPrevHalf, baseUv + d).r;
            float b = texture(uCurrHalf, baseUv + d + shiftPx * uTexel).r;
            sad += abs(a - b);
        }
    }
    return sad / 9.0;
}

void main() {
    float bestSad = PatchSad(vUv, vec2(0.0));
    vec2 bestFlow = vec2(0.0);
    for (int sy = -4; sy <= 4; sy += 2) {
        for (int sx = -4; sx <= 4; sx += 2) {
            if (sx == 0 && sy == 0) continue;
            vec2 cand = vec2(float(sx), float(sy));
            float sad = PatchSad(vUv, cand);
            // Small bias favoring zero-motion to suppress noise on flat regions.
            if (sad + 0.004 < bestSad) {
                bestSad = sad;
                bestFlow = cand;
            }
        }
    }
    if (uPacked8 != 0) {
        vec2 norm = clamp(bestFlow / 8.0 * 0.5 + 0.5, 0.0, 1.0);
        outFlow = vec4(norm, clamp(bestSad, 0.0, 1.0), 1.0);
    } else {
        outFlow = vec4(bestFlow, bestSad, 1.0);
    }
}
)";

// Pass 2B: Fine Bidirectional Flow + Static HUD Mask + Occlusion/Low-Texture Confidence (320x180).
// Outputs RGBA8: (pack(fx), pack(fy), confidence, hudMask). Max fine displacement = 12 px at 320x180.
const char *kFineFlowFrag300 = R"(#version 300 es
precision highp float;
uniform sampler2D uPrevFull;
uniform sampler2D uCurrFull;
uniform sampler2D uCoarseFlow;
uniform vec2 uTexel;
uniform int uCoarsePacked8;
in vec2 vUv;
out vec4 outData;

const float kMaxFinePx = 12.0;

float FineSadFwd(vec2 uv, vec2 shiftPx) {
    float sad = 0.0;
    for (int oy = -1; oy <= 1; ++oy) {
        for (int ox = -1; ox <= 1; ++ox) {
            vec2 d = vec2(float(ox), float(oy)) * uTexel;
            float a = texture(uPrevFull, uv + d).r;
            float b = texture(uCurrFull, uv + d + shiftPx * uTexel).r;
            sad += abs(a - b);
        }
    }
    return sad / 9.0;
}

void main() {
    vec4 coarseRaw = texture(uCoarseFlow, vUv);
    vec2 coarsePx = (uCoarsePacked8 != 0)
            ? ((coarseRaw.rg * 2.0 - 1.0) * 8.0)
            : coarseRaw.rg;
    vec2 initPx = clamp(coarsePx * 2.0, vec2(-kMaxFinePx), vec2(kMaxFinePx));

    float zeroSad = FineSadFwd(vUv, vec2(0.0));
    float bestSad = FineSadFwd(vUv, initPx);
    vec2 bestPx = initPx;
    if (zeroSad <= bestSad + 0.003) {
        bestSad = zeroSad;
        bestPx = vec2(0.0);
    }

    for (int sy = -2; sy <= 2; ++sy) {
        for (int sx = -2; sx <= 2; ++sx) {
            vec2 cand = clamp(initPx + vec2(float(sx), float(sy)), vec2(-kMaxFinePx), vec2(kMaxFinePx));
            float sad = FineSadFwd(vUv, cand);
            if (sad + 0.003 < bestSad) {
                bestSad = sad;
                bestPx = cand;
            }
        }
    }

    // Local spatial gradient and temporal diff for Static HUD / UI text protection.
    float cL = texture(uCurrFull, vUv).r;
    float pL = texture(uPrevFull, vUv).r;
    float tempDiff = abs(cL - pL);
    float gx = abs(texture(uCurrFull, vUv + vec2(uTexel.x, 0.0)).r -
                   texture(uCurrFull, vUv - vec2(uTexel.x, 0.0)).r);
    float gy = abs(texture(uCurrFull, vUv + vec2(0.0, uTexel.y)).r -
                   texture(uCurrFull, vUv - vec2(0.0, uTexel.y)).r);
    float grad = gx + gy;

    // Static HUD mask: sharp/stable pixels that barely changed between T_{n-1} and T_n.
    float hudMask = 0.0;
    if (tempDiff < 0.016 && (grad > 0.06 || zeroSad < 0.018)) {
        hudMask = 1.0;
    }

    // Bidirectional occlusion / consistency check via reverse sampling at target UV.
    vec2 dstUv = clamp(vUv + bestPx * uTexel, vec2(0.002), vec2(0.998));
    vec4 revCoarseRaw = texture(uCoarseFlow, dstUv);
    vec2 revCoarsePx = (uCoarsePacked8 != 0)
            ? ((revCoarseRaw.rg * 2.0 - 1.0) * 8.0)
            : revCoarseRaw.rg;
    float flowDisagreement = length(bestPx - revCoarsePx * 2.0) / kMaxFinePx;

    // Confidence gating: penalize high SAD, bidirectional disagreement, and flat/water flicker.
    float sadConf = clamp(1.0 - bestSad * 4.5, 0.0, 1.0);
    float bidirConf = clamp(1.0 - flowDisagreement * 1.4, 0.0, 1.0);
    float textureGate = smoothstep(0.012, 0.055, grad + tempDiff);
    float confidence = sadConf * bidirConf * mix(0.35, 1.0, textureGate);

    vec2 packedFlow = clamp(bestPx / kMaxFinePx * 0.5 + 0.5, 0.0, 1.0);
    outData = vec4(packedFlow, clamp(confidence, 0.0, 1.0), hudMask);
}
)";

// Pass 3: Strict Midpoint (t = 0.5) W3C sRGB Linear Synthesis with Hard Fallbacks to T_n.
const char *kSynthesizeFrag300 = R"(#version 300 es
precision highp float;
uniform sampler2D uPrevTex;
uniform sampler2D uCurrTex;
uniform sampler2D uFineFlow;
uniform sampler2D uSceneDiff;
uniform vec2 uFlowToUv;
uniform float uSceneCutThreshold;
uniform float uMinConfidence;
uniform float uAlpha;
in vec2 vUv;
out vec4 outColor;

vec3 SrgbToLinear(vec3 c) {
    vec3 lo = c / 12.92;
    vec3 hi = pow((c + 0.055) / 1.055, vec3(2.4));
    return mix(hi, lo, lessThanEqual(c, vec3(0.04045)));
}

vec3 LinearToSrgb(vec3 l) {
    vec3 lo = l * 12.92;
    vec3 hi = 1.055 * pow(max(l, vec3(0.0)), vec3(1.0 / 2.4)) - 0.055;
    return mix(hi, lo, lessThanEqual(l, vec3(0.0031308)));
}

void main() {
    // 9-tap global scene-cut estimate over cached 16x9 regional diff texture.
    float globalSad = 0.0;
    for (int y = 0; y < 3; ++y) {
        for (int x = 0; x < 3; ++x) {
            vec2 sp = vec2((float(x) + 0.5) / 3.0, (float(y) + 0.5) / 3.0);
            globalSad += texture(uSceneDiff, sp).r;
        }
    }
    globalSad /= 9.0;

    vec4 currSrgb = texture(uCurrTex, vUv);
    if (globalSad >= uSceneCutThreshold) {
        outColor = currSrgb;
        return;
    }

    vec4 flowData = texture(uFineFlow, vUv);
    float confidence = flowData.b;
    float hudMask = flowData.a;
    if (hudMask >= 0.5 || confidence < uMinConfidence) {
        outColor = currSrgb;
        return;
    }

    vec2 flowPx = (flowData.rg * 2.0 - 1.0) * 12.0;
    // 消除 8-bit 0.5 编码到 128/255 带来的约 +0.047px 静态偏置
    if (length(flowPx) < 0.1) {
        outColor = currSrgb;
        return;
    }
    float t = clamp(uAlpha, 0.05, 0.95);
    vec2 uvPrev = clamp(vUv - flowPx * uFlowToUv * t, vec2(0.001), vec2(0.999));
    vec2 uvCurr = clamp(vUv + flowPx * uFlowToUv * (1.0 - t), vec2(0.001), vec2(0.999));

    vec3 linPrev = SrgbToLinear(texture(uPrevTex, uvPrev).rgb);
    vec3 linCurr = SrgbToLinear(texture(uCurrTex, uvCurr).rgb);
    vec3 midSrgb = LinearToSrgb(mix(linPrev, linCurr, t));
    outColor = vec4(midSrgb, 1.0);
}
)";

GLuint CompileShader300(GLenum type, const char *src) {
    GLuint shader = glCreateShader(type);
    if (shader == 0) {
        return 0;
    }
    glShaderSource(shader, 1, &src, nullptr);
    glCompileShader(shader);
    GLint ok = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (ok != GL_TRUE) {
        char log[256] = {};
        glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
        LOGE("PreviewMemcPipeline: shader compile failed (0x%x): %s", type, log);
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

GLuint LinkProgram300(const char *vsSrc, const char *fsSrc) {
    GLuint vs = CompileShader300(GL_VERTEX_SHADER, vsSrc);
    GLuint fs = CompileShader300(GL_FRAGMENT_SHADER, fsSrc);
    if (vs == 0 || fs == 0) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        return 0;
    }
    GLuint prog = glCreateProgram();
    if (prog == 0) {
        glDeleteShader(vs);
        glDeleteShader(fs);
        return 0;
    }
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint linked = GL_FALSE;
    glGetProgramiv(prog, GL_LINK_STATUS, &linked);
    if (linked != GL_TRUE) {
        char log[256] = {};
        glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
        LOGE("PreviewMemcPipeline: program link failed: %s", log);
        glDeleteProgram(prog);
        return 0;
    }
    return prog;
}

bool CreateRenderTarget(GLuint &tex,
                        GLuint &fbo,
                        GLint internalFormat,
                        GLenum format,
                        GLenum type,
                        int32_t width,
                        int32_t height,
                        GLint filter) {
    glGenTextures(1, &tex);
    glGenFramebuffers(1, &fbo);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, internalFormat, width, height, 0, format, type, nullptr);

    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        glDeleteFramebuffers(1, &fbo);
        glDeleteTextures(1, &tex);
        fbo = 0;
        tex = 0;
        return false;
    }
    return true;
}

}  // namespace

bool PreviewMemcPipeline::EnsureInitialized(bool colorBufferFloatSupported) {
    if (initialized_) {
        return true;
    }
    if (init_failed_) {
        return false;
    }
    if (!BuildAllPrograms() || !AllocateFbos(colorBufferFloatSupported)) {
        Release();
        init_failed_ = true;
        return false;
    }
    initialized_ = true;
    return true;
}

bool PreviewMemcPipeline::BuildAllPrograms() {
    prog_luma_extract_ = LinkProgram300(kQuadVertexShader300, kLumaExtractFrag300);
    prog_luma_downsample_ = LinkProgram300(kQuadVertexShader300, kLumaDownsampleFrag300);
    prog_scene_diff_ = LinkProgram300(kQuadVertexShader300, kSceneDiffFrag300);
    prog_coarse_flow_ = LinkProgram300(kQuadVertexShader300, kCoarseFlowFrag300);
    prog_fine_flow_ = LinkProgram300(kQuadVertexShader300, kFineFlowFrag300);
    prog_synthesize_ = LinkProgram300(kQuadVertexShader300, kSynthesizeFrag300);
    return prog_luma_extract_ != 0 && prog_luma_downsample_ != 0 &&
           prog_scene_diff_ != 0 && prog_coarse_flow_ != 0 &&
           prog_fine_flow_ != 0 && prog_synthesize_ != 0;
}

bool PreviewMemcPipeline::AllocateFbos(bool tryFloatCoarseFlow) {
    for (int i = 0; i < 2; ++i) {
        if (!CreateRenderTarget(luma_full_tex_[i], luma_full_fbo_[i],
                                GL_R8, GL_RED, GL_UNSIGNED_BYTE,
                                kLumaFullW, kLumaFullH, GL_LINEAR)) {
            return false;
        }
        if (!CreateRenderTarget(luma_half_tex_[i], luma_half_fbo_[i],
                                GL_R8, GL_RED, GL_UNSIGNED_BYTE,
                                kLumaHalfW, kLumaHalfH, GL_LINEAR)) {
            return false;
        }
    }
    if (!CreateRenderTarget(scene_diff_tex_, scene_diff_fbo_,
                            GL_R8, GL_RED, GL_UNSIGNED_BYTE,
                            kSceneDiffW, kSceneDiffH, GL_LINEAR)) {
        return false;
    }

    using_float_coarse_flow_ = false;
    if (tryFloatCoarseFlow) {
        if (CreateRenderTarget(coarse_flow_tex_, coarse_flow_fbo_,
                               GL_RG16F, GL_RG, GL_HALF_FLOAT,
                               kLumaHalfW, kLumaHalfH, GL_LINEAR)) {
            using_float_coarse_flow_ = true;
        }
    }
    if (!using_float_coarse_flow_) {
        if (!CreateRenderTarget(coarse_flow_tex_, coarse_flow_fbo_,
                                GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE,
                                kLumaHalfW, kLumaHalfH, GL_LINEAR)) {
            return false;
        }
    }

    if (!CreateRenderTarget(fine_flow_tex_, fine_flow_fbo_,
                            GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE,
                            kLumaFullW, kLumaFullH, GL_LINEAR)) {
        return false;
    }
    return true;
}

void PreviewMemcPipeline::Release() {
    auto delProg = [](GLuint &p) {
        if (p != 0) {
            glDeleteProgram(p);
            p = 0;
        }
    };
    auto delTarget = [](GLuint &tex, GLuint &fbo) {
        if (fbo != 0) {
            glDeleteFramebuffers(1, &fbo);
            fbo = 0;
        }
        if (tex != 0) {
            glDeleteTextures(1, &tex);
            tex = 0;
        }
    };
    delProg(prog_luma_extract_);
    delProg(prog_luma_downsample_);
    delProg(prog_scene_diff_);
    delProg(prog_coarse_flow_);
    delProg(prog_fine_flow_);
    delProg(prog_synthesize_);
    for (int i = 0; i < 2; ++i) {
        delTarget(luma_full_tex_[i], luma_full_fbo_[i]);
        delTarget(luma_half_tex_[i], luma_half_fbo_[i]);
    }
    delTarget(scene_diff_tex_, scene_diff_fbo_);
    delTarget(coarse_flow_tex_, coarse_flow_fbo_);
    delTarget(fine_flow_tex_, fine_flow_fbo_);
    initialized_ = false;
    init_failed_ = false;
    using_float_coarse_flow_ = false;
    cached_flow_valid_ = false;
    cached_prev_tex_ = 0;
    cached_curr_tex_ = 0;
}

void PreviewMemcPipeline::DrawFullScreenQuad(GLuint program) const {
    static const GLfloat kPos[8] = {-1.0f, 1.0f, -1.0f, -1.0f, 1.0f, 1.0f, 1.0f, -1.0f};
    static const GLfloat kUv[8] = {0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 0.0f};
    glUseProgram(program);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, kPos);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 0, kUv);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisableVertexAttribArray(0);
    glDisableVertexAttribArray(1);
}

bool PreviewMemcPipeline::RenderMidpoint(GLuint prevTex,
                                         GLuint currTex,
                                         int32_t surfaceWidth,
                                         int32_t surfaceHeight,
                                         float sceneCutThreshold,
                                         float minConfidenceThreshold,
                                         float alpha,
                                         bool reuseCachedFlow) {
    if (!initialized_ || prevTex == 0 || currTex == 0 ||
        surfaceWidth <= 0 || surfaceHeight <= 0) {
        return false;
    }

    const bool canReuseFlow = reuseCachedFlow &&
                              cached_flow_valid_ &&
                              cached_prev_tex_ == prevTex &&
                              cached_curr_tex_ == currTex;

    if (!canReuseFlow) {
        const GLuint srcTextures[2] = {prevTex, currTex};

        // Pass 1A & 1B: Build 320x180 and 160x90 R8 luma pyramid for T_{n-1} and T_n.
        for (int i = 0; i < 2; ++i) {
            glBindFramebuffer(GL_FRAMEBUFFER, luma_full_fbo_[i]);
            glViewport(0, 0, kLumaFullW, kLumaFullH);
            glUseProgram(prog_luma_extract_);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, srcTextures[i]);
            glUniform1i(glGetUniformLocation(prog_luma_extract_, "uSrcTex"), 0);
            DrawFullScreenQuad(prog_luma_extract_);

            glBindFramebuffer(GL_FRAMEBUFFER, luma_half_fbo_[i]);
            glViewport(0, 0, kLumaHalfW, kLumaHalfH);
            glUseProgram(prog_luma_downsample_);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, luma_full_tex_[i]);
            glUniform1i(glGetUniformLocation(prog_luma_downsample_, "uSrcLuma"), 0);
            glUniform2f(glGetUniformLocation(prog_luma_downsample_, "uSrcTexel"),
                        1.0f / static_cast<float>(kLumaFullW),
                        1.0f / static_cast<float>(kLumaFullH));
            DrawFullScreenQuad(prog_luma_downsample_);
        }

        // Pass 1C: 16x9 regional diff for global scene-cut guard.
        glBindFramebuffer(GL_FRAMEBUFFER, scene_diff_fbo_);
        glViewport(0, 0, kSceneDiffW, kSceneDiffH);
        glUseProgram(prog_scene_diff_);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, luma_half_tex_[0]);
        glUniform1i(glGetUniformLocation(prog_scene_diff_, "uPrevHalf"), 0);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, luma_half_tex_[1]);
        glUniform1i(glGetUniformLocation(prog_scene_diff_, "uCurrHalf"), 1);
        glUniform2f(glGetUniformLocation(prog_scene_diff_, "uCellStep"),
                    0.33f / static_cast<float>(kSceneDiffW),
                    0.33f / static_cast<float>(kSceneDiffH));
        DrawFullScreenQuad(prog_scene_diff_);

        // Pass 2A: Coarse block-matching (160x90).
        glBindFramebuffer(GL_FRAMEBUFFER, coarse_flow_fbo_);
        glViewport(0, 0, kLumaHalfW, kLumaHalfH);
        glUseProgram(prog_coarse_flow_);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, luma_half_tex_[0]);
        glUniform1i(glGetUniformLocation(prog_coarse_flow_, "uPrevHalf"), 0);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, luma_half_tex_[1]);
        glUniform1i(glGetUniformLocation(prog_coarse_flow_, "uCurrHalf"), 1);
        glUniform2f(glGetUniformLocation(prog_coarse_flow_, "uTexel"),
                    1.0f / static_cast<float>(kLumaHalfW),
                    1.0f / static_cast<float>(kLumaHalfH));
        glUniform1i(glGetUniformLocation(prog_coarse_flow_, "uPacked8"),
                    using_float_coarse_flow_ ? 0 : 1);
        DrawFullScreenQuad(prog_coarse_flow_);

        // Pass 2B: Fine refinement + HUD static mask + occlusion/confidence (320x180).
        glBindFramebuffer(GL_FRAMEBUFFER, fine_flow_fbo_);
        glViewport(0, 0, kLumaFullW, kLumaFullH);
        glUseProgram(prog_fine_flow_);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, luma_full_tex_[0]);
        glUniform1i(glGetUniformLocation(prog_fine_flow_, "uPrevFull"), 0);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, luma_full_tex_[1]);
        glUniform1i(glGetUniformLocation(prog_fine_flow_, "uCurrFull"), 1);
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_2D, coarse_flow_tex_);
        glUniform1i(glGetUniformLocation(prog_fine_flow_, "uCoarseFlow"), 2);
        glUniform2f(glGetUniformLocation(prog_fine_flow_, "uTexel"),
                    1.0f / static_cast<float>(kLumaFullW),
                    1.0f / static_cast<float>(kLumaFullH));
        glUniform1i(glGetUniformLocation(prog_fine_flow_, "uCoarsePacked8"),
                    using_float_coarse_flow_ ? 0 : 1);
        DrawFullScreenQuad(prog_fine_flow_);

        cached_prev_tex_ = prevTex;
        cached_curr_tex_ = currTex;
        cached_flow_valid_ = true;
    }

    // Pass 3: W3C sRGB linear synthesis at phase alpha to default surface.
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, surfaceWidth, surfaceHeight);
    glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(prog_synthesize_);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, prevTex);
    glUniform1i(glGetUniformLocation(prog_synthesize_, "uPrevTex"), 0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, currTex);
    glUniform1i(glGetUniformLocation(prog_synthesize_, "uCurrTex"), 1);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, fine_flow_tex_);
    glUniform1i(glGetUniformLocation(prog_synthesize_, "uFineFlow"), 2);
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D, scene_diff_tex_);
    glUniform1i(glGetUniformLocation(prog_synthesize_, "uSceneDiff"), 3);
    glUniform2f(glGetUniformLocation(prog_synthesize_, "uFlowToUv"),
                1.0f / static_cast<float>(kLumaFullW),
                1.0f / static_cast<float>(kLumaFullH));
    glUniform1f(glGetUniformLocation(prog_synthesize_, "uSceneCutThreshold"), sceneCutThreshold);
    glUniform1f(glGetUniformLocation(prog_synthesize_, "uMinConfidence"), minConfidenceThreshold);
    glUniform1f(glGetUniformLocation(prog_synthesize_, "uAlpha"), alpha);
    DrawFullScreenQuad(prog_synthesize_);

    glActiveTexture(GL_TEXTURE0);
    return true;
}

}  // namespace petit::preview
