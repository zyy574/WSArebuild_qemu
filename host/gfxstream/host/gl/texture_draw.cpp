// Copyright (C) 2015 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "texture_draw.h"

#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include <algorithm>
#include <string>

#include "OpenGLESDispatch/DispatchTables.h"
#include "gfxstream/common/logging.h"

#ifndef NDEBUG
#define DEBUG_TEXTURE_DRAW
#endif

namespace gfxstream {
namespace host {
namespace gl {
namespace {


#ifdef _WIN32
#include <windows.h>
#include <GL/wglext.h>
#include <string>
#endif

// P0: TextureDraw dispatch selector. Our arm64 backend build lacks
// USE_ANGLE_SHADER_PARSER (see shader_parser.cpp: without it every
// translation fails and the empty-invalid placeholder is substituted),
// so EVERY shader routed through the translator s_gles2 dispatch fails
// to compile - TextureDraw's blit program included (guest rendering
// survives via Vulkan fallback). In native-WGL mode (P0_EGL2EGL=0)
// load host GL entry points directly via wglGetProcAddress and use
// desktop GLSL 330 sources for TextureDraw only. EglOnEgl mode keeps
// the translator path unchanged.
#ifdef _WIN32
GLESv2Dispatch s_hostGl;
bool s_hostGlTried = false;
bool s_useHostGl = false;

bool tdLoadHostGl() {
    if (s_hostGlTried) return s_useHostGl;
    s_hostGlTried = true;
    const char* mode = getenv("P0_EGL2EGL");
    if (!mode || std::string(mode) != "0") return false;
    /* P0 (R132): host-direct TextureDraw binds the texture by raw
     * name via ICD entry points, but ColorBufferGl textures are
     * translator LOCAL names (s_gles2 is the translator dispatch).
     * Binding a local number as an ICD name in the display context
     * samples a wrong/empty texture -> black window (screencap,
     * which readbacks via the helper context, was fine). The R74
     * fallback shader transpiler now compiles TextureDraw ES3.00
     * sources through the translator, so default to the translator
     * dispatch (display context shares the helper share group, so
     * local-name binds resolve correctly). Host-direct remains
     * available via P0_TD_HOST=1 for diagnostics. */
    {
        const char* tdHost = getenv("P0_TD_HOST");
        if (!tdHost || std::string(tdHost) != "1") return false;
    }
    /* Backend does not link opengl32.lib (translator resolves GL at
     * runtime); fetch wglGetProcAddress itself dynamically. */
    typedef void* (WINAPI* PFNWGLGETPROCADDRESS)(const char*);
    HMODULE opengl32 = GetModuleHandleA("opengl32.dll");
    PFNWGLGETPROCADDRESS pfnGetProc = opengl32
        ? reinterpret_cast<PFNWGLGETPROCADDRESS>(
              GetProcAddress(opengl32, "wglGetProcAddress"))
        : nullptr;
    if (!pfnGetProc) return false;
#define TD_LOAD(field) \
    s_hostGl.field = reinterpret_cast<decltype(s_hostGl.field)>(pfnGetProc(#field))
    TD_LOAD(glActiveTexture);
    TD_LOAD(glAttachShader);
    TD_LOAD(glBindBuffer);
    TD_LOAD(glBindTexture);
    TD_LOAD(glBlendFunc);
    TD_LOAD(glBufferData);
    TD_LOAD(glClear);
    TD_LOAD(glClearColor);
    TD_LOAD(glCompileShader);
    TD_LOAD(glCreateProgram);
    TD_LOAD(glCreateShader);
    TD_LOAD(glDeleteBuffers);
    TD_LOAD(glDeleteProgram);
    TD_LOAD(glDeleteShader);
    TD_LOAD(glDeleteTextures);
    TD_LOAD(glDisable);
    TD_LOAD(glDisableVertexAttribArray);
    TD_LOAD(glDrawElements);
    TD_LOAD(glEnable);
    TD_LOAD(glEnableVertexAttribArray);
    TD_LOAD(glGenBuffers);
    TD_LOAD(glGenTextures);
    TD_LOAD(glGetAttribLocation);
    TD_LOAD(glGetError);
    TD_LOAD(glGetIntegerv);
    TD_LOAD(glGetProgramInfoLog);
    TD_LOAD(glGetProgramiv);
    TD_LOAD(glGetShaderInfoLog);
    TD_LOAD(glGetShaderiv);
    TD_LOAD(glGetString);
    TD_LOAD(glGetUniformfv);
    TD_LOAD(glGetUniformLocation);
    TD_LOAD(glLinkProgram);
    TD_LOAD(glPixelStorei);
    TD_LOAD(glShaderSource);
    TD_LOAD(glTexImage2D);
    TD_LOAD(glTexParameteri);
    TD_LOAD(glTexSubImage2D);
    TD_LOAD(glUniform1f);
    TD_LOAD(glUniform1i);
    TD_LOAD(glUniform2f);
    TD_LOAD(glUniform4f);
    TD_LOAD(glUniformMatrix4fv);
    TD_LOAD(glUseProgram);
    TD_LOAD(glValidateProgram);
    TD_LOAD(glVertexAttribPointer);
#undef TD_LOAD
    s_useHostGl = s_hostGl.glCreateShader && s_hostGl.glCompileShader &&
                  s_hostGl.glCreateProgram && s_hostGl.glDrawElements;
    return s_useHostGl;
}
bool tdIsHost() { return tdLoadHostGl(); }
const GLESv2Dispatch* td() { return tdLoadHostGl() ? &s_hostGl : &s_gles2; }
#else
bool tdIsHost() { return false; }
const GLESv2Dispatch* td() { return &s_gles2; }
#endif

// Helper function to create a new shader.
// |shaderType| is the shader type (e.g. GL_VERTEX_SHADER).
// |shaderText| is a 0-terminated C string for the shader source to use.
// On success, return the handle of the new compiled shader, or 0 on failure.
GLuint createShader(GLint shaderType, const char* shaderText) {
    // Create new shader handle and attach source.
    GLuint shader = td()->glCreateShader(shaderType);
    if (!shader) {
        return 0;
    }
    const GLchar* text = static_cast<const GLchar*>(shaderText);
    const GLint textLen = ::strlen(shaderText);
    td()->glShaderSource(shader, 1, &text, &textLen);

    // Compiler the shader.
    GLint success;
    td()->glCompileShader(shader);
    td()->glGetShaderiv(shader, GL_COMPILE_STATUS, &success);
    if (success == GL_FALSE) {
        GLint infoLogLength;
        td()->glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &infoLogLength);
        std::string infoLog(infoLogLength + 1, '\0');
        td()->glGetShaderInfoLog(shader, infoLogLength, 0, &infoLog[0]);
        GFXSTREAM_ERROR("%s: TextureDraw shader compile failed: \n%s", __func__, shaderText);
        GFXSTREAM_ERROR("%s: Info log: %s", __func__, infoLog.c_str());
        GFXSTREAM_ERROR("[p0-diag] ctx GL_VERSION=%s GL_RENDERER=%s GLSL=%s err=0x%x",
                        (const char*)td()->glGetString(GL_VERSION),
                        (const char*)td()->glGetString(GL_RENDERER),
                        (const char*)td()->glGetString(0x8B8C),
                        (unsigned)td()->glGetError());
        td()->glDeleteShader(shader);

        // No point in continuing as it's going to be a black screen.
        // Send a crash report.
        // emugl::emugl_crash_reporter(
        //     "FATAL: Could not compile shader for guest framebuffer blit. "
        //     "There may be an issue with the GPU drivers on your machine. "
        //     "Try using software rendering; launch the emulator "
        //     "from the command line with -gpu swiftshader_indirect. ");
        /* P0: degrade instead of fatal - headless runs never blit, and
         * Microsoft OpenGL-on-D3D12 silently rejects this transpiled
         * ES1.00 shader (empty info log). TextureDraw ctor already
         * handles link failure (mProgram=0) and draw() guards it. */
        GFXSTREAM_ERROR("Could not compile shader for guest framebuffer blit (degraded, continuing).");
    }

    return shader;
}

// No scaling / projection since we want to fill the whole viewport with
// the texture, hence a trivial vertex shader that only supports translation.
// Note: we used to have a proper free-angle rotation support in this shader,
//  but looks like SwiftShader doesn't support either complicated calculations
//  for gl_Position/varyings or just doesn't like trigonometric functions in
//  shader; anyway the new code has hardcoded texture coordinate mapping for
//  different rotation angles and works in both native OpenGL and SwiftShader.
/* P0: ES 3.00 rewrite - the version-less ES1.00 form fails ANGLE
 * translation on ES3 host contexts (empty invalid placeholder),
 * which Microsoft Mesa then rejects silently. Names preserved so
 * glGetAttribLocation("position"/"inCoord") still binds. */
const char kVertexShaderSource[] =
    "#version 300 es\n"
    "in vec2 position;\n"
    "in vec2 inCoord;\n"
    "out vec2 outCoord;\n"
    "uniform vec2 translation;\n"
    "uniform vec2 scale;\n"
    "uniform vec2 coordTranslation;\n"
    "uniform vec2 coordScale;\n"

    "void main(void) {\n"
    "  gl_Position.xy = position.xy * scale.xy - translation.xy;\n"
    "  gl_Position.zw = vec2(0.0, 1.0);\n"
    "  outCoord = inCoord * coordScale + coordTranslation;\n"
    "}\n";

// Similarly, just interpolate texture coordinates.
/* P0: ES 3.00 rewrite, see vertex shader note above. */
const char kFragmentShaderSource[] =
    "#version 300 es\n"
    "#define HWC2_COMPOSITION_DEVICE 2\n"
    "precision mediump float;\n"
    "in highp vec2 outCoord;\n"
    "uniform sampler2D tex;\n"
    "uniform float alpha;\n"
    "uniform int composeMode;\n"
    "uniform vec4 color ;\n"
    "uniform mat4 colorTransform;\n"
    "out vec4 fragColor;\n"

    "void main(void) {\n"
    "  vec4 outColor;\n"
    "  if (composeMode == HWC2_COMPOSITION_DEVICE) {\n"
    "    outColor = alpha * texture(tex, outCoord);\n"
    "  } else {\n"
    "    outColor = alpha * color;\n"
    "  }\n"
    "  outColor = colorTransform * outColor;\n"
    "  fragColor = outColor;\n"
    "}\n";
/* P0: desktop GLSL 330 variants for the host-direct dispatch path. */
const char kVertexShaderSourceGL[] =
    "#version 330 core\n"
    "in vec2 position;\n"
    "in vec2 inCoord;\n"
    "out vec2 outCoord;\n"
    "uniform vec2 translation;\n"
    "uniform vec2 scale;\n"
    "uniform vec2 coordTranslation;\n"
    "uniform vec2 coordScale;\n"
    "void main(void) {\n"
    "  gl_Position.xy = position.xy * scale.xy - translation.xy;\n"
    "  gl_Position.zw = vec2(0.0, 1.0);\n"
    "  outCoord = inCoord * coordScale + coordTranslation;\n"
    "}\n";

const char kFragmentShaderSourceGL[] =
    "#version 330 core\n"
    "in vec2 outCoord;\n"
    "uniform sampler2D tex;\n"
    "uniform float alpha;\n"
    "uniform int composeMode;\n"
    "uniform vec4 color;\n"
    "uniform mat4 colorTransform;\n"
    "out vec4 fragColor;\n"
    "#define HWC2_COMPOSITION_DEVICE 2\n"
    "void main(void) {\n"
    "  vec4 outColor;\n"
    "  if (composeMode == HWC2_COMPOSITION_DEVICE) {\n"
    "    outColor = alpha * texture(tex, outCoord);\n"
    "  } else {\n"
    "    outColor = alpha * color;\n"
    "  }\n"
    "  outColor = colorTransform * outColor;\n"
    "  fragColor = outColor;\n"
    "}\n";



static const GLfloat kIdentityMatrix[16] = {
    1.0f, 0.0f, 0.0f, 0.0f,
    0.0f, 1.0f, 0.0f, 0.0f,
    0.0f, 0.0f, 1.0f, 0.0f,
    0.0f, 0.0f, 0.0f, 1.0f,
};

// Hard-coded arrays of vertex information.
struct Vertex {
    float pos[2];
    float coord[2];
};

const Vertex kVertices[] = {
    // 0 degree
    {{ +1, -1 }, { +1, +0 }},
    {{ +1, +1 }, { +1, +1 }},
    {{ -1, +1 }, { +0, +1 }},
    {{ -1, -1 }, { +0, +0 }},
    // 90 degree clock-wise
    {{ +1, -1 }, { +1, +1 }},
    {{ +1, +1 }, { +0, +1 }},
    {{ -1, +1 }, { +0, +0 }},
    {{ -1, -1 }, { +1, +0 }},
    // 180 degree clock-wise
    {{ +1, -1 }, { +0, +1 }},
    {{ +1, +1 }, { +0, +0 }},
    {{ -1, +1 }, { +1, +0 }},
    {{ -1, -1 }, { +1, +1 }},
    // 270 degree clock-wise
    {{ +1, -1 }, { +0, +0 }},
    {{ +1, +1 }, { +1, +0 }},
    {{ -1, +1 }, { +1, +1 }},
    {{ -1, -1 }, { +0, +1 }},
    // flip horizontally
    {{ +1, -1 }, { +0, +0 }},
    {{ +1, +1 }, { +0, +1 }},
    {{ -1, +1 }, { +1, +1 }},
    {{ -1, -1 }, { +1, +0 }},
    // flip vertically
    {{ +1, -1 }, { +1, +1 }},
    {{ +1, +1 }, { +1, +0 }},
    {{ -1, +1 }, { +0, +0 }},
    {{ -1, -1 }, { +0, +1 }},
    // flip source image horizontally, the rotate 90 degrees clock-wise
    {{ +1, -1 }, { +0, +1 }},
    {{ +1, +1 }, { +1, +1 }},
    {{ -1, +1 }, { +1, +0 }},
    {{ -1, -1 }, { +0, +0 }},
    // flip source image vertically, the rotate 90 degrees clock-wise
    {{ +1, -1 }, { +1, +0 }},
    {{ +1, +1 }, { +0, +0 }},
    {{ -1, +1 }, { +0, +1 }},
    {{ -1, -1 }, { +1, +1 }},
};

// Vertex indices for predefined rotation angles.
const GLubyte kIndices[] = {
    0, 1, 2, 2, 3, 0,      // 0
    4, 5, 6, 6, 7, 4,      // 90
    8, 9, 10, 10, 11, 8,   // 180
    12, 13, 14, 14, 15, 12, // 270
    16, 17, 18 ,18, 19, 16, // flip h
    20, 21, 22, 22, 23, 20, // flip v
    24, 25, 26, 26, 27, 24, // flip h, 90
    28, 29, 30, 30, 31, 28  // flip v, 90
};

const GLint kIndicesPerDraw = 6;

}  // namespace

TextureDraw::TextureDraw()
    : mVertexShader(0),
      mFragmentShader(0),
      mProgram(0),
      mCoordTranslation(-1),
      mCoordScale(-1),
      mPositionSlot(-1),
      mInCoordSlot(-1),
      mScaleSlot(-1),
      mTextureSlot(-1),
      mTranslationSlot(-1),
      mColorTransform(-1) {
    // Create shaders and program.
    mVertexShader = createShader(GL_VERTEX_SHADER,
                                 tdIsHost() ? kVertexShaderSourceGL : kVertexShaderSource);
    mFragmentShader = createShader(GL_FRAGMENT_SHADER,
                                   tdIsHost() ? kFragmentShaderSourceGL : kFragmentShaderSource);

    mProgram = td()->glCreateProgram();
    td()->glAttachShader(mProgram, mVertexShader);
    td()->glAttachShader(mProgram, mFragmentShader);

    GLint success;
    td()->glLinkProgram(mProgram);
    td()->glGetProgramiv(mProgram, GL_LINK_STATUS, &success);
    if (success == GL_FALSE) {
        GLchar messages[256];
        td()->glGetProgramInfoLog(
                mProgram, sizeof(messages), 0, &messages[0]);
        GFXSTREAM_ERROR("%s: Could not create/link program: %s\n", __FUNCTION__, messages);
        td()->glDeleteProgram(mProgram);
        mProgram = 0;
        return;
    }

    td()->glUseProgram(mProgram);

    // Retrieve attribute/uniform locations.
    mPositionSlot = td()->glGetAttribLocation(mProgram, "position");
    td()->glEnableVertexAttribArray(mPositionSlot);

    mInCoordSlot = td()->glGetAttribLocation(mProgram, "inCoord");
    td()->glEnableVertexAttribArray(mInCoordSlot);

    mAlpha = td()->glGetUniformLocation(mProgram, "alpha");
    mComposeMode = td()->glGetUniformLocation(mProgram, "composeMode");
    mColor = td()->glGetUniformLocation(mProgram, "color");
    mCoordTranslation = td()->glGetUniformLocation(mProgram, "coordTranslation");
    mCoordScale = td()->glGetUniformLocation(mProgram, "coordScale");
    mScaleSlot = td()->glGetUniformLocation(mProgram, "scale");
    mTranslationSlot = td()->glGetUniformLocation(mProgram, "translation");
    mTextureSlot = td()->glGetUniformLocation(mProgram, "tex");
    mColorTransform = td()->glGetUniformLocation(mProgram, "colorTransform");

    // set default uniform values
    td()->glUniform1f(mAlpha, 1.0);
    td()->glUniform1i(mComposeMode, HWC2_COMPOSITION_DEVICE);
    td()->glUniform2f(mTranslationSlot, 0.0, 0.0);
    td()->glUniform2f(mScaleSlot, 1.0, 1.0);
    td()->glUniform2f(mCoordTranslation, 0.0, 0.0);
    td()->glUniform2f(mCoordScale, 1.0, 1.0);
    td()->glUniformMatrix4fv(mColorTransform, 1, GL_FALSE, kIdentityMatrix);

#if 0
    GFXSTREAM_INFO("SLOTS position=%d inCoord=%d texture=%d translation=%d\n",
          mPositionSlot, mInCoordSlot, mTextureSlot, mTranslationSlot);
#endif

    // Create vertex and index buffers.
    td()->glGenBuffers(1, &mVertexBuffer);
    td()->glBindBuffer(GL_ARRAY_BUFFER, mVertexBuffer);
    td()->glBufferData(
            GL_ARRAY_BUFFER, sizeof(kVertices), kVertices, GL_STATIC_DRAW);

    td()->glGenBuffers(1, &mIndexBuffer);
    td()->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mIndexBuffer);
    td()->glBufferData(GL_ELEMENT_ARRAY_BUFFER,
                         sizeof(kIndices),
                         kIndices,
                         GL_STATIC_DRAW);

    // Reset state.
    td()->glUseProgram(0);
    td()->glDisableVertexAttribArray(mPositionSlot);
    td()->glDisableVertexAttribArray(mInCoordSlot);
    td()->glBindBuffer(GL_ARRAY_BUFFER, 0);
    td()->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);

    GLenum err = td()->glGetError();
    if (err != GL_NO_ERROR) {
        GFXSTREAM_ERROR("TextureDraw::%s: GL error=0x%x\n",
                        __FUNCTION__, err);
    }

    mMaskLayer.create();
    mBackgroundLayer.create();
    mBackgroundOffset[0] = 0.0f;
    mBackgroundOffset[1] = 0.0f;
    mBackgroundSize[0] = 1.0f;
    mBackgroundSize[1] = 1.0f;
}

bool TextureDraw::drawImpl(GLuint texture, float rotation, float dx, float dy, float scaleX,
                           float scaleY, bool wantOverlay,
                           const std::optional<std::array<float, 16>>& colorTransform) {
    if (!mProgram) {
        GFXSTREAM_ERROR("%s: no program\n", __FUNCTION__);
        return false;
    }

    // TODO(digit): Save previous program state.

    td()->glUseProgram(mProgram);

#ifdef DEBUG_TEXTURE_DRAW
    GLenum err = td()->glGetError();
    if (err != GL_NO_ERROR) {
        GFXSTREAM_ERROR("%s: Could not use program error=0x%x\n", __FUNCTION__, err);
    }
#endif

    // Setup the |position| attribute values.
    td()->glBindBuffer(GL_ARRAY_BUFFER, mVertexBuffer);

#ifdef DEBUG_TEXTURE_DRAW
    err = td()->glGetError();
    if (err != GL_NO_ERROR) {
        GFXSTREAM_ERROR("%s: Could not bind GL_ARRAY_BUFFER error=0x%x\n", __FUNCTION__, err);
    }
#endif

    td()->glEnableVertexAttribArray(mPositionSlot);
    td()->glVertexAttribPointer(mPositionSlot,
                                  2,
                                  GL_FLOAT,
                                  GL_FALSE,
                                  sizeof(Vertex),
                                  0);

#ifdef DEBUG_TEXTURE_DRAW
    err = td()->glGetError();
    if (err != GL_NO_ERROR) {
        GFXSTREAM_ERROR("%s: Could glVertexAttribPointer with mPositionSlot error=0x%x\n",
                        __FUNCTION__, err);
    }
#endif

    // Setup the |inCoord| attribute values.
    td()->glEnableVertexAttribArray(mInCoordSlot);
    td()->glVertexAttribPointer(mInCoordSlot,
                                  2,
                                  GL_FLOAT,
                                  GL_FALSE,
                                  sizeof(Vertex),
                                  reinterpret_cast<GLvoid*>(
                                        static_cast<uintptr_t>(
                                                offsetof(Vertex, coord))));

#ifdef DEBUG_TEXTURE_DRAW
    // Validate program, just to be sure.
    td()->glValidateProgram(mProgram);
    GLint validState = 0;
    td()->glGetProgramiv(mProgram, GL_VALIDATE_STATUS, &validState);
    if (validState == GL_FALSE) {
        GLchar messages[256] = {};
        td()->glGetProgramInfoLog(
                mProgram, sizeof(messages), 0, &messages[0]);
        GFXSTREAM_ERROR("%s: Could not run program: '%s'\n", __FUNCTION__, messages);
        return false;
    }
#endif

    // Do the rendering.
    td()->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mIndexBuffer);
#ifdef DEBUG_TEXTURE_DRAW
    err = td()->glGetError();
    if (err != GL_NO_ERROR) {
        GFXSTREAM_ERROR("%s: Could not glBindBuffer(GL_ELEMENT_ARRAY_BUFFER) error=0x%x\n",
                        __FUNCTION__, err);
    }
#endif

    // We may only get 0, 90, 180, 270 in |rotation| so far.
    const int intRotation = ((int)rotation)/90;
    assert(intRotation >= 0 && intRotation <= 3);
    intptr_t indexShift = 0;
    switch (intRotation) {
    case 0:
        indexShift = 5 * kIndicesPerDraw;
        break;
    case 1:
        indexShift = 7 * kIndicesPerDraw;
        break;
    case 2:
        indexShift = 4 * kIndicesPerDraw;
        break;
    case 3:
        indexShift = 6 * kIndicesPerDraw;
        break;
    }
    // Move the background check before the clear so the full-viewport opaque
    // post path can skip the clear entirely.
    const bool drawBackground = wantOverlay && mBackgroundLayer.preDraw();
    const bool wantMask = wantOverlay && mMaskLayer.isValid();
    const bool fullViewportPost = !drawBackground && !wantMask && rotation == 0.0f &&
                                  dx == 0.0f && dy == 0.0f && scaleX == 1.0f && scaleY == 1.0f &&
                                  texture != 0;
    if (!fullViewportPost) {
        td()->glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        td()->glClear(GL_COLOR_BUFFER_BIT);
    }

    if (drawBackground) {
        td()->glUniform2f(mScaleSlot, 1.0f, 1.0f);
        td()->glDisable(GL_BLEND);

        GLfloat prevCoordTranslation[2];
        GLfloat prevCoordScale[2];
        td()->glGetUniformfv(mProgram, mCoordTranslation, prevCoordTranslation);
        td()->glGetUniformfv(mProgram, mCoordScale, prevCoordScale);

        td()->glUniform2f(mCoordTranslation, mBackgroundOffset[0], mBackgroundOffset[1]);
        td()->glUniform2f(mCoordScale, mBackgroundSize[0], mBackgroundSize[1]);

        mBackgroundLayer.draw(mProgram, mScaleSlot, indexShift);

        // reset previous values
        td()->glUniform2f(mCoordTranslation, prevCoordTranslation[0], prevCoordTranslation[1]);
        td()->glUniform2f(mCoordScale, prevCoordScale[0], prevCoordScale[1]);
    }

    if (fullViewportPost) {
        // The composed display texture covers the entire viewport 1:1, so
        // alpha blending against a cleared back buffer is a no-op. Copy it
        // directly instead of clear + full-screen blend.
        td()->glDisable(GL_BLEND);
    } else {
        td()->glEnable(GL_BLEND);
        if (drawBackground) {
            td()->glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_COLOR);
        }else {
            td()->glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        }
    }

    const bool hasGuestDisplay = (scaleX > 0.0f && scaleY > 0.0f);
    if (hasGuestDisplay) {
        // setup the |texture| and uniform values.
        td()->glActiveTexture(GL_TEXTURE0);
        td()->glBindTexture(GL_TEXTURE_2D, texture);
        td()->glUniform1i(mTextureSlot, 0);
        td()->glUniform1i(mComposeMode, HWC2_COMPOSITION_DEVICE);
        td()->glUniform2f(mTranslationSlot, dx, dy);
        td()->glUniform2f(mScaleSlot, scaleX, scaleY);
        if (colorTransform.has_value()) {
            td()->glUniformMatrix4fv(mColorTransform, 1, GL_FALSE, &(colorTransform.value()[0]));
        } else {
            td()->glUniformMatrix4fv(mColorTransform, 1, GL_FALSE, kIdentityMatrix);
        }

        td()->glDrawElements(GL_TRIANGLES, kIndicesPerDraw, GL_UNSIGNED_BYTE,
                               (const GLvoid*)indexShift);

        if (colorTransform.has_value()) {
            // Reset color transform to identity, if set
            td()->glUniformMatrix4fv(mColorTransform, 1, GL_FALSE, kIdentityMatrix);
        }
    }

    if (wantMask) {
        mMaskLayer.draw(mProgram, mScaleSlot, indexShift);
        // Reset to the "normal" texture
        if (hasGuestDisplay) {
            td()->glBindTexture(GL_TEXTURE_2D, texture);
        }
    }

#ifdef DEBUG_TEXTURE_DRAW
    err = td()->glGetError();
    if (err != GL_NO_ERROR) {
        GFXSTREAM_ERROR("%s: Could not glDrawElements() error=0x%x\n", __FUNCTION__, err);
    }
#endif

    // TODO(digit): Restore previous program state.
    // For now, reset back to zero and assume other users will
    // follow the same protocol.
    td()->glUseProgram(0);
    td()->glDisableVertexAttribArray(mPositionSlot);
    td()->glDisableVertexAttribArray(mInCoordSlot);
    td()->glBindBuffer(GL_ARRAY_BUFFER, 0);
    td()->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);

    return true;
}

TextureDraw::~TextureDraw() {
    td()->glDeleteBuffers(1, &mIndexBuffer);
    td()->glDeleteBuffers(1, &mVertexBuffer);

    if (mFragmentShader) {
        td()->glDeleteShader(mFragmentShader);
    }
    if (mVertexShader) {
        td()->glDeleteShader(mVertexShader);
    }
    mMaskLayer.destroy();
}

void TextureDraw::setScreenMask(int width, int height, const uint8_t* rgbaData) {
    mMaskLayer.update(width, height, rgbaData);
}

void TextureDraw::setScreenBackground(int width, int height, const uint8_t* rgbaData) {
    mBackgroundLayer.update(width, height, rgbaData);
}

void TextureDraw::preDrawLayer() {
    if (!mProgram) {
        GFXSTREAM_ERROR("%s: no program\n", __FUNCTION__);
        return;
    }
    td()->glUseProgram(mProgram);
#ifdef DEBUG_TEXTURE_DRAW
    GLenum err = td()->glGetError();
    if (err != GL_NO_ERROR) {
        GFXSTREAM_ERROR("%s: Could not use program error=0x%x\n", __FUNCTION__, err);
    }
#endif

    td()->glBindBuffer(GL_ARRAY_BUFFER, mVertexBuffer);
#ifdef DEBUG_TEXTURE_DRAW
    err = td()->glGetError();
    if (err != GL_NO_ERROR) {
        GFXSTREAM_ERROR("%s: Could not bind GL_ARRAY_BUFFER error=0x%x\n", __FUNCTION__, err);
    }
#endif
    td()->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mIndexBuffer);
#ifdef DEBUG_TEXTURE_DRAW
    err = td()->glGetError();
    if (err != GL_NO_ERROR) {
        GFXSTREAM_ERROR("%s: Could not glBindBuffer(GL_ELEMENT_ARRAY_BUFFER) error=0x%x\n",
                        __FUNCTION__, err);
    }
#endif

    td()->glEnableVertexAttribArray(mPositionSlot);
    td()->glVertexAttribPointer(mPositionSlot,
                                  2,
                                  GL_FLOAT,
                                  GL_FALSE,
                                  sizeof(Vertex),
                                  0);

    td()->glEnableVertexAttribArray(mInCoordSlot);
    td()->glVertexAttribPointer(mInCoordSlot,
                                  2,
                                  GL_FLOAT,
                                  GL_FALSE,
                                  sizeof(Vertex),
                                  reinterpret_cast<GLvoid*>(
                                        static_cast<uintptr_t>(
                                                offsetof(Vertex, coord))));
#ifdef DEBUG_TEXTURE_DRAW
    err = td()->glGetError();
    if (err != GL_NO_ERROR) {
        GFXSTREAM_ERROR("%s: Could glVertexAttribPointer with mPositionSlot error=0x%x\n",
                        __FUNCTION__, err);
    }
#endif

    // set composition default
    td()->glUniform1i(mComposeMode, HWC2_COMPOSITION_DEVICE);
    td()->glActiveTexture(GL_TEXTURE0);
    td()->glUniform1i(mTextureSlot, 0);
    td()->glEnable(GL_BLEND);
    td()->glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
}

void TextureDraw::prepareForDrawLayer() {
    // clear color
    td()->glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    // A compose frame draws several layers with the same program/buffers/
    // attribute layout. Bind them once here instead of once per layer.
    preDrawLayer();
    mLayerStateReady = true;
}

void TextureDraw::drawLayer(const ComposeLayer& layer, int frameWidth, int frameHeight, int cbWidth,
                            int cbHeight, GLuint texture,
                            const std::optional<std::array<float, 16>>& colorTransform) {
    if (!mLayerStateReady) {
        preDrawLayer();
    }
    switch(layer.composeMode) {
        case HWC2_COMPOSITION_DEVICE:
            td()->glBindTexture(GL_TEXTURE_2D, texture);
            break;
        case HWC2_COMPOSITION_SOLID_COLOR: {
            td()->glUniform1i(mComposeMode, layer.composeMode);
            td()->glUniform4f(mColor,
                                layer.color.r/255.0, layer.color.g/255.0,
                                layer.color.b/255.0, layer.color.a/255.0);
            break;
        }
        case HWC2_COMPOSITION_CLIENT:
        case HWC2_COMPOSITION_CURSOR:
        case HWC2_COMPOSITION_SIDEBAND:
        case HWC2_COMPOSITION_INVALID:
        default:
            GFXSTREAM_ERROR("%s: invalid composition mode %d", __FUNCTION__, layer.composeMode);
            return;
    }

    switch(layer.blendMode) {
        case HWC2_BLEND_MODE_NONE:
            td()->glDisable(GL_BLEND);
            break;
        case HWC2_BLEND_MODE_PREMULTIPLIED:
            break;
        case HWC2_BLEND_MODE_INVALID:
        case HWC2_BLEND_MODE_COVERAGE:
        default:
            GFXSTREAM_ERROR("%s: invalid blendMode %d", __FUNCTION__, layer.blendMode);
            return;
    }

    td()->glUniform1f(mAlpha, layer.alpha);

    if (colorTransform.has_value()) {
        td()->glUniformMatrix4fv(mColorTransform, 1, GL_FALSE, &(colorTransform.value()[0]));
    } else {
        td()->glUniformMatrix4fv(mColorTransform, 1, GL_FALSE, kIdentityMatrix);
    }

    float edges[4];
    edges[0] = 1 - 2.0 * (frameWidth - layer.displayFrame.left)/frameWidth;
    edges[1] = 1 - 2.0 * (frameHeight - layer.displayFrame.top)/frameHeight;
    edges[2] = 1 - 2.0 * (frameWidth - layer.displayFrame.right)/frameWidth;
    edges[3] = 1- 2.0 * (frameHeight - layer.displayFrame.bottom)/frameHeight;

    float crop[4];
    crop[0] = layer.crop.left/cbWidth;
    crop[1] = layer.crop.top/cbHeight;
    crop[2] = layer.crop.right/cbWidth;
    crop[3] = layer.crop.bottom/cbHeight;

    // setup the |translation| uniform value.
    td()->glUniform2f(mTranslationSlot, (-edges[2] - edges[0])/2,
                        (-edges[3] - edges[1])/2);
    td()->glUniform2f(mScaleSlot, (edges[2] - edges[0])/2,
                        (edges[1] - edges[3])/2);
    td()->glUniform2f(mCoordTranslation, crop[0], crop[3]);
    td()->glUniform2f(mCoordScale, crop[2] - crop[0], crop[1] - crop[3]);

    intptr_t indexShift;
    switch(layer.transform) {
    case HWC_TRANSFORM_ROT_90:
        indexShift = 1 * kIndicesPerDraw;
        break;
    case HWC_TRANSFORM_ROT_180:
        indexShift = 2 * kIndicesPerDraw;
        break;
    case HWC_TRANSFORM_ROT_270:
        indexShift = 3 * kIndicesPerDraw;
        break;
    case HWC_TRANSFORM_FLIP_H:
        indexShift = 4 * kIndicesPerDraw;
        break;
    case HWC_TRANSFORM_FLIP_V:
        indexShift = 5 * kIndicesPerDraw;
        break;
    case HWC_TRANSFORM_FLIP_H_ROT_90:
        indexShift = 6 * kIndicesPerDraw;
        break;
    case HWC_TRANSFORM_FLIP_V_ROT_90:
        indexShift = 7 * kIndicesPerDraw;
        break;
    default:
        indexShift = 0;
    }
    td()->glDrawElements(GL_TRIANGLES, kIndicesPerDraw, GL_UNSIGNED_BYTE,
                           (const GLvoid*)indexShift);
#ifdef DEBUG_TEXTURE_DRAW
    GLenum err = td()->glGetError();
    if (err != GL_NO_ERROR) {
        GFXSTREAM_ERROR("%s: Could not glDrawElements() error=0x%x\n", __FUNCTION__, err);
    }
#endif

    // restore the default value for the next draw layer
    if (layer.composeMode != HWC2_COMPOSITION_DEVICE) {
        td()->glUniform1i(mComposeMode, HWC2_COMPOSITION_DEVICE);
    }
    if (layer.blendMode != HWC2_BLEND_MODE_PREMULTIPLIED) {
        td()->glEnable(GL_BLEND);
        td()->glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    }
}

// Do Post right after drawing each layer, so keep using this program
void TextureDraw::cleanupForDrawLayer() {
    mLayerStateReady = false;
    td()->glUniform1f(mAlpha, 1.0);
    td()->glUniformMatrix4fv(mColorTransform, 1, GL_FALSE, kIdentityMatrix);
    td()->glUniform1i(mComposeMode, HWC2_COMPOSITION_DEVICE);
    td()->glUniform2f(mTranslationSlot, 0.0, 0.0);
    td()->glUniform2f(mScaleSlot, 1.0, 1.0);
    td()->glUniform2f(mCoordTranslation, 0.0, 0.0);
    td()->glUniform2f(mCoordScale, 1.0, 1.0);
}

TextureDraw::TexturedLayer::TexturedLayer()
    : mTexture(0),
      mTextureWidth(0),
      mTextureHeight(0),
      mTextureDirty(false),
      mIsValid(false),
      mShouldReallocateTexture(true) {}

bool TextureDraw::TexturedLayer::create() {
    // Create a texture handle for use with an overlay mask
    td()->glGenTextures(1, &mTexture);

#ifdef DEBUG_TEXTURE_DRAW
    GLenum err = td()->glGetError();
    if (err != GL_NO_ERROR) {
        GFXSTREAM_ERROR("TexturedLayer::%s: Could not create layer texture error=0x%x\n",
                        __FUNCTION__, err);
    }
#endif

    return true;
}

void TextureDraw::TexturedLayer::update(int width, int height, const uint8_t* rgbaData) {
    std::lock_guard<std::mutex> lock(mMutex);
    if (width <= 0 || height <= 0 || rgbaData == nullptr) {
        mIsValid = false;
        mTextureDirty = false;
        return;
    }

    mShouldReallocateTexture = (width > mTextureWidth) || (height > mTextureHeight);
    auto nextMaskTextureWidth = std::max(width, mTextureWidth);
    auto nextMaskTextureHeight = std::max(height, mTextureHeight);
    mPixelData.resize(nextMaskTextureWidth * nextMaskTextureHeight * 4);
    // Save the data for use in the right context
    std::copy(rgbaData, rgbaData + width * height * 4, mPixelData.begin());

    mTextureDirty = true;
    mWidth = width;
    mHeight = height;
}

void TextureDraw::TexturedLayer::destroy() {
    if (mTexture) {
        td()->glDeleteTextures(1, &mTexture);
    }
}

bool TextureDraw::TexturedLayer::isValid() {
    std::lock_guard<std::mutex> lock(mMutex);
    return mIsValid;
}

bool TextureDraw::TexturedLayer::preDraw() {
    std::lock_guard<std::mutex> lock(mMutex);
    if (mTextureDirty) {
        // Create a texture from the mask image and make it
        // available to be blended
        GLint prevUnpackAlignment;
        td()->glGetIntegerv(GL_UNPACK_ALIGNMENT, &prevUnpackAlignment);
        td()->glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

        td()->glBindTexture(GL_TEXTURE_2D, mTexture);

        td()->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        td()->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

        td()->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        td()->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

        if (mShouldReallocateTexture) {
            mTextureWidth = mWidth;
            mTextureHeight = mHeight;
            // mPixelData is actually not used here, we only use
            // glTexImage2D here to resize the texture
            td()->glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, mTextureWidth, mTextureHeight, 0,
                                 GL_RGBA, GL_UNSIGNED_BYTE, mPixelData.data());
            mShouldReallocateTexture = false;
        }

        // Put the new texture in the center.
        td()->glTexSubImage2D(GL_TEXTURE_2D, 0, (mTextureWidth - mWidth) / 2,
                                (mTextureHeight - mHeight) / 2, mWidth, mHeight, GL_RGBA,
                                GL_UNSIGNED_BYTE, mPixelData.data());

        td()->glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        td()->glEnable(GL_BLEND);

        td()->glPixelStorei(GL_UNPACK_ALIGNMENT, prevUnpackAlignment);

        mTextureDirty = false;
        mIsValid = true;
    }

    return mIsValid;
}

void TextureDraw::TexturedLayer::draw(GLuint program, GLint scaleSlot, intptr_t indexShift) {
    bool shouldDrawMask = preDraw();

    if (shouldDrawMask) {
        GLfloat prevScale[2];
        td()->glGetUniformfv(program, scaleSlot, prevScale);
        td()->glEnable(GL_BLEND);

        GLfloat overlayScale[2];
        // Scale the texture to only show that actual mask.
        overlayScale[0] =
            static_cast<float>(mTextureWidth) / static_cast<float>(mWidth) * prevScale[0];
        overlayScale[1] =
            static_cast<float>(mTextureHeight) / static_cast<float>(mHeight) * prevScale[1];
        td()->glUniform2f(scaleSlot, overlayScale[0], overlayScale[1]);

        // mTexture should only be accessed on the thread where drawImpl is
        // called, hence no need for lock.
        td()->glBindTexture(GL_TEXTURE_2D, mTexture);
        td()->glDrawElements(GL_TRIANGLES, kIndicesPerDraw, GL_UNSIGNED_BYTE,
                               (const GLvoid*)indexShift);

        td()->glUniform2f(scaleSlot, prevScale[0], prevScale[1]);
    }
}

}  // namespace gl
}  // namespace host
}  // namespace gfxstream
