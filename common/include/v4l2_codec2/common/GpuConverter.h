// Copyright 2026 Daniele Baracchi. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef ANDROID_V4L2_CODEC2_COMMON_GPU_CONVERTER_H
#define ANDROID_V4L2_CODEC2_COMMON_GPU_CONVERTER_H

#include <map>
#include <memory>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>

#include <C2Buffer.h>
#include <ui/Size.h>

namespace android {

// Converts RGBA graphic buffers to NV12 with the GPU (OpenGL ES 3), for encoders
// fed from an input surface: the CPU never touches the pixels.
//
// The RGBA input is sampled through an EGLImage of its gralloc buffer. The NV12
// output is written through two EGLImages of the output dma-buf, its Y plane as
// R8 and its interleaved UV plane as GR88, with the layout of the output buffer.
// The colors are converted as libyuv's ABGRToNV12 does (BT.601, limited range).
//
// All calls must come from the same thread.
class GpuConverter {
public:
    ~GpuConverter();

    GpuConverter(const GpuConverter&) = delete;
    GpuConverter& operator=(const GpuConverter&) = delete;

    // Set up EGL and the shaders; nullptr if the GPU cannot do it.
    static std::unique_ptr<GpuConverter> create();

    // The layout of an NV12 output buffer: a dma-buf and its two planes.
    struct Nv12Layout {
        int fd;
        uint32_t yOffset;
        uint32_t yStride;
        uint32_t uvOffset;
        uint32_t uvStride;
    };

    // Convert the visible part of |input| (RGBA) into |output|; false on error, in which case
    // the caller should convert with the CPU.
    bool convert(const C2ConstGraphicBlock& input, const Nv12Layout& output,
                 const ui::Size& visibleSize);

private:
    GpuConverter() = default;
    bool initialize();
    bool makeCurrent();

    // A render target on a plane of an output buffer.
    struct Target {
        EGLImageKHR image = EGL_NO_IMAGE_KHR;
        GLuint texture = 0;
        GLuint framebuffer = 0;
    };
    struct OutputTargets {
        Target y;
        Target uv;
    };
    bool createTarget(int fd, uint32_t fourcc, int width, int height, uint32_t offset,
                      uint32_t stride, Target* target);
    void destroyTarget(Target* target);
    const OutputTargets* outputTargets(const Nv12Layout& output, const ui::Size& visibleSize);

    EGLDisplay mDisplay = EGL_NO_DISPLAY;
    EGLContext mContext = EGL_NO_CONTEXT;
    GLuint mProgramY = 0;
    GLuint mProgramUV = 0;
    GLint mSizeY = -1;
    GLint mSizeUV = -1;
    GLuint mInputTexture = 0;
    GLuint mVertexArray = 0;

    // The output buffers are a fixed set: keep their render targets, by dma-buf fd.
    std::map<int, OutputTargets> mOutputs;
    ui::Size mOutputsSize;

    PFNEGLCREATEIMAGEKHRPROC mCreateImage = nullptr;
    PFNEGLDESTROYIMAGEKHRPROC mDestroyImage = nullptr;
    void (*mImageTargetTexture)(GLenum, void*) = nullptr;
};

}  // namespace android

#endif  // ANDROID_V4L2_CODEC2_COMMON_GPU_CONVERTER_H
