// Copyright 2026 Daniele Baracchi. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//#define LOG_NDEBUG 0
#define LOG_TAG "GpuConverter"

#include <v4l2_codec2/common/GpuConverter.h>

#include <GLES2/gl2ext.h>
#include <C2AllocatorGralloc.h>
#include <ui/GraphicBuffer.h>
#include <utils/Log.h>
#include <utils/Trace.h>

namespace android {
namespace {

constexpr uint32_t fourcc(char a, char b, char c, char d) {
    return static_cast<uint32_t>(a) | static_cast<uint32_t>(b) << 8 |
           static_cast<uint32_t>(c) << 16 | static_cast<uint32_t>(d) << 24;
}
constexpr uint32_t kDrmFormatR8 = fourcc('R', '8', ' ', ' ');
constexpr uint32_t kDrmFormatGR88 = fourcc('G', 'R', '8', '8');

// A triangle covering the whole viewport.
const char kVertexShader[] = R"(#version 300 es
void main() {
    vec2 p = vec2(float((gl_VertexID & 1) << 2), float((gl_VertexID & 2) << 1));
    gl_Position = vec4(p - 1.0, 0.0, 1.0);
}
)";

// Memory row r of the output is sampled from memory row r of the input: both the
// framebuffer and the texture start at the first row in memory.
const char kFragmentShaderY[] = R"(#version 300 es
#extension GL_OES_EGL_image_external_essl3 : require
precision highp float;
uniform samplerExternalOES tex;
uniform vec2 size;
out vec4 color;
void main() {
    vec3 rgb = texture(tex, gl_FragCoord.xy / size).rgb;
    color = vec4(dot(rgb, vec3(0.2578, 0.5039, 0.0977)) + 16.0 / 255.0, 0.0, 0.0, 1.0);
}
)";

// One UV pair per 2x2 pixels: sampling between the four texels averages them.
const char kFragmentShaderUV[] = R"(#version 300 es
#extension GL_OES_EGL_image_external_essl3 : require
precision highp float;
uniform samplerExternalOES tex;
uniform vec2 size;
out vec4 color;
void main() {
    vec3 rgb = texture(tex, gl_FragCoord.xy * 2.0 / size).rgb;
    float u = dot(rgb, vec3(-0.1484, -0.2891, 0.4375)) + 128.0 / 255.0;
    float v = dot(rgb, vec3(0.4375, -0.3672, -0.0703)) + 128.0 / 255.0;
    color = vec4(u, v, 0.0, 1.0);
}
)";

GLuint compileShader(GLenum type, const char* source) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint ok = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512] = {};
        glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
        ALOGE("Shader compilation failed: %s", log);
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

GLuint linkProgram(const char* fragmentSource) {
    GLuint vs = compileShader(GL_VERTEX_SHADER, kVertexShader);
    GLuint fs = compileShader(GL_FRAGMENT_SHADER, fragmentSource);
    if (!vs || !fs) {
        glDeleteShader(vs);
        glDeleteShader(fs);
        return 0;
    }
    GLuint program = glCreateProgram();
    glAttachShader(program, vs);
    glAttachShader(program, fs);
    glLinkProgram(program);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[512] = {};
        glGetProgramInfoLog(program, sizeof(log), nullptr, log);
        ALOGE("Program link failed: %s", log);
        glDeleteProgram(program);
        return 0;
    }
    return program;
}

}  // namespace

// static
std::unique_ptr<GpuConverter> GpuConverter::create() {
    std::unique_ptr<GpuConverter> converter(new GpuConverter());
    if (!converter->initialize()) return nullptr;
    return converter;
}

bool GpuConverter::initialize() {
    ATRACE_CALL();
    mDisplay = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (mDisplay == EGL_NO_DISPLAY || !eglInitialize(mDisplay, nullptr, nullptr)) {
        ALOGE("Cannot initialize EGL (0x%x)", eglGetError());
        return false;
    }

    // Android's EGL loader does not list EGL_EXT_image_dma_buf_import, which it passes to
    // the driver all the same: the first import of an output plane tells.
    const char* extensions = eglQueryString(mDisplay, EGL_EXTENSIONS);
    for (const char* name : {"EGL_KHR_surfaceless_context", "EGL_ANDROID_image_native_buffer"}) {
        if (!extensions || !strstr(extensions, name)) {
            ALOGE("Missing EGL extension %s", name);
            return false;
        }
    }

    const EGLint configAttribs[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT_KHR, EGL_NONE};
    EGLConfig config;
    EGLint numConfigs = 0;
    if (!eglChooseConfig(mDisplay, configAttribs, &config, 1, &numConfigs) || numConfigs < 1) {
        ALOGE("No GLES 3 EGL config (0x%x)", eglGetError());
        return false;
    }
    const EGLint contextAttribs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    mContext = eglCreateContext(mDisplay, config, EGL_NO_CONTEXT, contextAttribs);
    if (mContext == EGL_NO_CONTEXT) {
        ALOGE("Cannot create a GLES 3 context (0x%x)", eglGetError());
        return false;
    }
    if (!makeCurrent()) return false;

    mCreateImage = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(
            eglGetProcAddress("eglCreateImageKHR"));
    mDestroyImage = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(
            eglGetProcAddress("eglDestroyImageKHR"));
    mImageTargetTexture = reinterpret_cast<void (*)(GLenum, void*)>(
            eglGetProcAddress("glEGLImageTargetTexture2DOES"));
    if (!mCreateImage || !mDestroyImage || !mImageTargetTexture) {
        ALOGE("Missing EGLImage entry points");
        return false;
    }

    mProgramY = linkProgram(kFragmentShaderY);
    mProgramUV = linkProgram(kFragmentShaderUV);
    if (!mProgramY || !mProgramUV) return false;
    mSizeY = glGetUniformLocation(mProgramY, "size");
    mSizeUV = glGetUniformLocation(mProgramUV, "size");

    glGenTextures(1, &mInputTexture);
    glGenVertexArrays(1, &mVertexArray);

    ALOGI("GPU conversion ready: %s, %s", glGetString(GL_RENDERER), glGetString(GL_VERSION));
    return true;
}

GpuConverter::~GpuConverter() {
    if (mDisplay == EGL_NO_DISPLAY) return;
    if (mContext != EGL_NO_CONTEXT && makeCurrent()) {
        for (auto& [fd, targets] : mOutputs) {
            destroyTarget(&targets.y);
            destroyTarget(&targets.uv);
        }
        glDeleteTextures(1, &mInputTexture);
        glDeleteVertexArrays(1, &mVertexArray);
        glDeleteProgram(mProgramY);
        glDeleteProgram(mProgramUV);
    }
    eglMakeCurrent(mDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (mContext != EGL_NO_CONTEXT) eglDestroyContext(mDisplay, mContext);
    eglReleaseThread();
}

bool GpuConverter::makeCurrent() {
    if (eglGetCurrentContext() == mContext) return true;
    if (!eglMakeCurrent(mDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, mContext)) {
        ALOGE("eglMakeCurrent failed (0x%x)", eglGetError());
        return false;
    }
    return true;
}

bool GpuConverter::createTarget(int fd, uint32_t format, int width, int height, uint32_t offset,
                                uint32_t stride, Target* target) {
    const EGLint attribs[] = {EGL_WIDTH,
                              width,
                              EGL_HEIGHT,
                              height,
                              EGL_LINUX_DRM_FOURCC_EXT,
                              static_cast<EGLint>(format),
                              EGL_DMA_BUF_PLANE0_FD_EXT,
                              fd,
                              EGL_DMA_BUF_PLANE0_OFFSET_EXT,
                              static_cast<EGLint>(offset),
                              EGL_DMA_BUF_PLANE0_PITCH_EXT,
                              static_cast<EGLint>(stride),
                              EGL_NONE};
    target->image = mCreateImage(mDisplay, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attribs);
    if (target->image == EGL_NO_IMAGE_KHR) {
        ALOGE("Cannot import the output plane (fd %d, offset %u, stride %u): 0x%x", fd, offset,
              stride, eglGetError());
        return false;
    }
    glGenTextures(1, &target->texture);
    glBindTexture(GL_TEXTURE_2D, target->texture);
    mImageTargetTexture(GL_TEXTURE_2D, target->image);
    glGenFramebuffers(1, &target->framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, target->framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target->texture,
                           0);
    GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        ALOGE("Output plane not renderable (0x%x)", status);
        return false;
    }
    return true;
}

void GpuConverter::destroyTarget(Target* target) {
    if (target->framebuffer) glDeleteFramebuffers(1, &target->framebuffer);
    if (target->texture) glDeleteTextures(1, &target->texture);
    if (target->image != EGL_NO_IMAGE_KHR) mDestroyImage(mDisplay, target->image);
    *target = Target();
}

const GpuConverter::OutputTargets* GpuConverter::outputTargets(const Nv12Layout& output,
                                                               const ui::Size& visibleSize) {
    if (visibleSize != mOutputsSize) {
        for (auto& [fd, targets] : mOutputs) {
            destroyTarget(&targets.y);
            destroyTarget(&targets.uv);
        }
        mOutputs.clear();
        mOutputsSize = visibleSize;
    }
    auto it = mOutputs.find(output.fd);
    if (it != mOutputs.end()) return &it->second;

    OutputTargets targets;
    if (!createTarget(output.fd, kDrmFormatR8, visibleSize.width, visibleSize.height,
                      output.yOffset, output.yStride, &targets.y) ||
        !createTarget(output.fd, kDrmFormatGR88, visibleSize.width / 2, visibleSize.height / 2,
                      output.uvOffset, output.uvStride, &targets.uv)) {
        destroyTarget(&targets.y);
        destroyTarget(&targets.uv);
        return nullptr;
    }
    return &mOutputs.emplace(output.fd, targets).first->second;
}

bool GpuConverter::convert(const C2ConstGraphicBlock& input, const Nv12Layout& output,
                           const ui::Size& visibleSize) {
    ATRACE_CALL();
    if (!makeCurrent()) return false;

    const OutputTargets* targets = outputTargets(output, visibleSize);
    if (!targets) return false;

    // The input: an EGLImage of its gralloc buffer, for this frame only.
    uint32_t width, height, format, stride, igbpSlot, generation;
    uint64_t usage, igbpId;
    _UnwrapNativeCodec2GrallocMetadata(input.handle(), &width, &height, &format, &usage, &stride,
                                       &generation, &igbpId, &igbpSlot);
    native_handle_t* handle = UnwrapNativeCodec2GrallocHandle(input.handle());
    sp<GraphicBuffer> buffer = new GraphicBuffer(handle, GraphicBuffer::CLONE_HANDLE, width,
                                                 height, format, 1, usage, stride);
    native_handle_delete(handle);
    if (buffer->initCheck() != OK) {
        ALOGE("Cannot wrap the input buffer");
        return false;
    }
    const EGLint imageAttribs[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
    EGLImageKHR inputImage =
            mCreateImage(mDisplay, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID,
                         static_cast<EGLClientBuffer>(buffer->getNativeBuffer()), imageAttribs);
    if (inputImage == EGL_NO_IMAGE_KHR) {
        ALOGE("Cannot import the input buffer (format %u): 0x%x", format, eglGetError());
        return false;
    }
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, mInputTexture);
    mImageTargetTexture(GL_TEXTURE_EXTERNAL_OES, inputImage);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    glBindVertexArray(mVertexArray);
    glActiveTexture(GL_TEXTURE0);
    const float w = static_cast<float>(visibleSize.width);
    const float h = static_cast<float>(visibleSize.height);

    glBindFramebuffer(GL_FRAMEBUFFER, targets->y.framebuffer);
    glViewport(0, 0, visibleSize.width, visibleSize.height);
    glUseProgram(mProgramY);
    glUniform2f(mSizeY, w, h);
    glDrawArrays(GL_TRIANGLES, 0, 3);

    glBindFramebuffer(GL_FRAMEBUFFER, targets->uv.framebuffer);
    glViewport(0, 0, visibleSize.width / 2, visibleSize.height / 2);
    glUseProgram(mProgramUV);
    glUniform2f(mSizeUV, w, h);
    glDrawArrays(GL_TRIANGLES, 0, 3);

    // The encoder reads the output as soon as it is queued.
    glFinish();
    mDestroyImage(mDisplay, inputImage);

    GLenum error = glGetError();
    if (error != GL_NO_ERROR) {
        ALOGE("GL error 0x%x during the conversion", error);
        return false;
    }
    return true;
}

}  // namespace android
