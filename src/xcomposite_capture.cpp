/*
 * @file    xcomposite_capture.cpp
 * @brief   XComposite + EGLImage + GL FBO + CUDA-GL interop 零拷贝采集。
 *
 *          每个顶层窗口：
 *              XCompositeNameWindowPixmap -> eglCreateImageKHR(NATIVE_PIXMAP)
 *              -> glEGLImageTargetTexture2DOES（零拷贝纹理）
 *          按窗口树/堆叠序合成到内部 FBO；
 *          FBO 纹理在初始化时注册为 CUDA-GL resource，每帧 map 得到 CUarray，
 *          直接作为 NVENC 的 CUDAARRAY 输入 —— CPU 不参与像素搬运。
 */
#include "capture_backend.h"

#if defined(MEDIAFILTER2_WITH_X11) && defined(MEDIAFILTER2_WITH_CUDA)

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xcomposite.h>

#include <epoxy/egl.h>
#include <epoxy/gl.h>

#include <cuda.h>
#include <cudaGL.h>
#include <cuda_runtime_api.h>

#include <atomic>
#include <cstring>
#include <set>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "mediafilter2/buffer/gl_texture_surface.h"
#include "mediafilter2/capture/capture_exclusion.h"

namespace zMedia
{
namespace
{

std::atomic<uint64_t> g_xErrors{0};

int xErrorHandler(Display*, XErrorEvent*)
{
    g_xErrors.fetch_add(1, std::memory_order_relaxed);
    return 0;
}

const char* kVertexShader =
    "#version 330 core\n"
    "out vec2 uv; uniform vec4 rect; uniform vec2 outsize;\n"
    "void main(){\n"
    "  vec2 v[4]=vec2[4](vec2(0,0),vec2(1,0),vec2(0,1),vec2(1,1));\n"
    "  uv=v[gl_VertexID];\n"
    "  vec2 p = rect.xy + uv*rect.zw;\n"
    "  vec2 ndc = p/outsize*2.0-1.0;\n"
    "  gl_Position=vec4(ndc.x,-ndc.y,0,1);\n"
    "}\n";

const char* kFragmentShader =
    "#version 330 core\n"
    "in vec2 uv; out vec4 o; uniform sampler2D tex;\n"
    "void main(){ o = texture(tex, vec2(uv.x, 1.0-uv.y)); }\n";

GLuint compileShader(GLenum type, const char* source)
{
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok)
    {
        char log[1024] = {0};
        glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

GLuint linkProgram(const char* vertexSource, const char* fragmentSource)
{
    GLuint vertex = compileShader(GL_VERTEX_SHADER, vertexSource);
    GLuint fragment = compileShader(GL_FRAGMENT_SHADER, fragmentSource);
    if (vertex == 0 || fragment == 0)
        return 0;

    GLuint program = glCreateProgram();
    glAttachShader(program, vertex);
    glAttachShader(program, fragment);
    glLinkProgram(program);
    glDeleteShader(vertex);
    glDeleteShader(fragment);

    GLint ok = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (!ok)
    {
        char log[1024] = {0};
        glGetProgramInfoLog(program, sizeof(log), nullptr, log);
        glDeleteProgram(program);
        return 0;
    }
    return program;
}

MediaBuffer::Desc videoDesc(const PICTURE_FORMAT& format)
{
    MediaBuffer::Desc desc;
    desc.type = MediaBuffer::Type::Video;
    desc.video = format;
    desc.payloadSize = GetPictureSize(format);
    return desc;
}

class XCompositeCaptureBackend : public CaptureBackend
{
public:
    struct Slot
    {
        GLuint texture = 0;
        GLuint fbo = 0;
        CUgraphicsResource resource = nullptr;
        bool mapped = false;
        std::atomic<bool> inUse{false};
        std::atomic<bool> pendingUnmap{false};
    };

    struct SlotLease
    {
        std::shared_ptr<Slot> slot;
        ~SlotLease()
        {
            slot->inUse.store(false, std::memory_order_release);
            slot->pendingUnmap.store(true, std::memory_order_release);
        }
    };

    struct WindowEntry
    {
        Window id = 0;
        Pixmap pixmap = 0;
        EGLImageKHR image = EGL_NO_IMAGE_KHR;
        GLuint texture = 0;
        int x = 0;
        int y = 0;
        int w = 0;
        int h = 0;
        bool seen = false;
        bool broken = false;
    };

    explicit XCompositeCaptureBackend(size_t buffers) : m_bufferCount(buffers >= 2 ? buffers : 2) {}

    ~XCompositeCaptureBackend() override { stop(); }

    bool start(Display* display, Window root, int x, int y, int width, int height, int /*fps*/,
               std::string* error) override
    {
        stop();

        m_display = display;
        m_root = root;
        m_x = x;
        m_y = y;
        m_width = width;
        m_height = height;

        if (!XCompositeQueryExtension(m_display, &m_compositeEventBase, &m_compositeErrorBase))
        {
            if (error != nullptr)
                *error = "X Composite extension unavailable";
            stop();
            return false;
        }

        m_previousErrorHandler = XSetErrorHandler(xErrorHandler);

        cudaFree(nullptr);
        if (cuCtxGetCurrent(&m_cudaContext) != CUDA_SUCCESS || m_cudaContext == nullptr)
        {
            if (error != nullptr)
                *error = "no CUDA context";
            stop();
            return false;
        }

        if (!initEgl(width, height, error))
        {
            stop();
            return false;
        }

        if (!probeComposite(error))
        {
            stop();
            return false;
        }

        if (!initGl(width, height, error))
        {
            stop();
            return false;
        }

        // GL 资源在 start 线程创建完毕；释放 current，让 source worker makeCurrent
        eglMakeCurrent(m_eglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);

        if (error != nullptr)
            error->clear();
        return true;
    }

    void stop() override
    {
        if (m_eglDisplay != EGL_NO_DISPLAY && m_eglContext != EGL_NO_CONTEXT)
            eglMakeCurrent(m_eglDisplay, m_eglSurface, m_eglSurface, m_eglContext);

        // 确保 CUDA primary context 在当前线程可用
        cudaFree(nullptr);

        for (auto& slot : m_slots)
        {
            if (slot->resource != nullptr)
            {
                if (slot->mapped)
                {
                    cuGraphicsUnmapResources(1, &slot->resource, nullptr);
                    slot->mapped = false;
                }
                cuGraphicsUnregisterResource(slot->resource);
                slot->resource = nullptr;
            }
            if (slot->fbo != 0)
                glDeleteFramebuffers(1, &slot->fbo);
            if (slot->texture != 0)
                glDeleteTextures(1, &slot->texture);
        }
        m_slots.clear();

        for (auto& entry : m_windows)
            freeWindowEntry(entry);
        m_windows.clear();

        if (m_program != 0)
        {
            glDeleteProgram(m_program);
            m_program = 0;
        }
        if (m_vao != 0)
        {
            glDeleteVertexArrays(1, &m_vao);
            m_vao = 0;
        }

        if (m_eglDisplay != EGL_NO_DISPLAY)
        {
            eglMakeCurrent(m_eglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            if (m_eglSurface != EGL_NO_SURFACE)
                eglDestroySurface(m_eglDisplay, m_eglSurface);
            if (m_eglContext != EGL_NO_CONTEXT)
                eglDestroyContext(m_eglDisplay, m_eglContext);
            eglTerminate(m_eglDisplay);
        }

        m_eglSurface = EGL_NO_SURFACE;
        m_eglContext = EGL_NO_CONTEXT;
        m_eglDisplay = EGL_NO_DISPLAY;

        m_createImage = nullptr;
        m_destroyImage = nullptr;
        m_imageTargetTexture = nullptr;

        if (m_previousErrorHandler != nullptr)
        {
            XSetErrorHandler(m_previousErrorHandler);
            m_previousErrorHandler = nullptr;
        }

        m_display = nullptr;
        m_root = 0;
        m_cudaContext = nullptr;
    }

    bool makeCurrent() override
    {
        if (m_eglDisplay == EGL_NO_DISPLAY)
            return false;
        if (!eglMakeCurrent(m_eglDisplay, m_eglSurface, m_eglSurface, m_eglContext))
            return false;
        cudaFree(nullptr);
        return true;
    }

    void unmapAll() override
    {
        for (auto& slot : m_slots)
        {
            if (slot->mapped)
            {
                cuGraphicsUnmapResources(1, &slot->resource, nullptr);
                slot->mapped = false;
            }
        }
    }

    void releaseCurrent() override
    {
        if (m_eglDisplay != EGL_NO_DISPLAY)
            eglMakeCurrent(m_eglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    }

    BufferPtr acquire(int64_t pts, int64_t duration, std::string* error) override
    {
        // 先处理上一帧编码完成后归还的 slot（unmap 必须在 GL/CUDA 上下文线程做）
        for (auto& slot : m_slots)
        {
            if (slot->pendingUnmap.exchange(false, std::memory_order_acq_rel) && slot->mapped)
            {
                cuGraphicsUnmapResources(1, &slot->resource, nullptr);
                slot->mapped = false;
            }
        }

        std::shared_ptr<Slot> slot;
        for (auto& candidate : m_slots)
        {
            bool expected = false;
            if (!candidate->pendingUnmap.load(std::memory_order_acquire)
                && candidate->inUse.compare_exchange_strong(expected, true,
                                                            std::memory_order_acq_rel))
            {
                slot = candidate;
                break;
            }
        }
        if (!slot)
            return BufferPtr();

        if (!renderFrame(slot->fbo, error))
        {
            slot->inUse.store(false, std::memory_order_release);
            return BufferPtr();
        }

        CUarray array = nullptr;
        if (cuGraphicsMapResources(1, &slot->resource, nullptr) != CUDA_SUCCESS)
        {
            if (error != nullptr)
                *error = "cuGraphicsMapResources failed";
            slot->inUse.store(false, std::memory_order_release);
            return BufferPtr();
        }
        slot->mapped = true;

        if (cuGraphicsSubResourceGetMappedArray(&array, slot->resource, 0, 0) != CUDA_SUCCESS
            || array == nullptr)
        {
            if (error != nullptr)
                *error = "cuGraphicsSubResourceGetMappedArray failed";
            cuGraphicsUnmapResources(1, &slot->resource, nullptr);
            slot->mapped = false;
            slot->inUse.store(false, std::memory_order_release);
            return BufferPtr();
        }

        const size_t bytes = static_cast<size_t>(m_width) * m_height * 4;
        auto surface = std::make_shared<GlTextureSurface>(array, bytes, m_width, m_height,
                                                          slot->texture);
        const PICTURE_FORMAT format(m_width, m_height, PIXFMT_E_BGRX);
        BufferPtr buffer = MediaBuffer::create(videoDesc(format), surface);
        if (!buffer)
        {
            cuGraphicsUnmapResources(1, &slot->resource, nullptr);
            slot->mapped = false;
            slot->inUse.store(false, std::memory_order_release);
            return BufferPtr();
        }

        buffer->setPts(pts);
        buffer->setDuration(duration);

        // 扇出时 clone 共享 CUarray；owner token 跟随所有 clone，
        // 最后一个分支释放后才 unmap/复用 slot。
        auto lease = std::make_shared<SlotLease>();
        lease->slot = slot;
        buffer->setOwnerToken(lease);
        return buffer;
    }

    const char* name() const override { return "xcomposite"; }
    uint64_t xErrors() const override { return m_xErrors.load(std::memory_order_relaxed); }

private:
    bool initEgl(int width, int height, std::string* error)
    {
        m_eglDisplay = eglGetDisplay(reinterpret_cast<EGLNativeDisplayType>(m_display));
        if (m_eglDisplay == EGL_NO_DISPLAY || !eglInitialize(m_eglDisplay, nullptr, nullptr))
        {
            if (error != nullptr)
                *error = "eglInitialize failed";
            return false;
        }

        if (!eglBindAPI(EGL_OPENGL_API))
        {
            if (error != nullptr)
                *error = "eglBindAPI(EGL_OPENGL_API) failed";
            return false;
        }

        const char* extensions = eglQueryString(m_eglDisplay, EGL_EXTENSIONS);
        if (extensions == nullptr
            || std::strstr(extensions, "EGL_KHR_image_pixmap") == nullptr)
        {
            if (error != nullptr)
                *error = "EGL_KHR_image_pixmap not supported";
            return false;
        }

        m_createImage = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(
            eglGetProcAddress("eglCreateImageKHR"));
        m_destroyImage = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(
            eglGetProcAddress("eglDestroyImageKHR"));
        m_imageTargetTexture = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
            eglGetProcAddress("glEGLImageTargetTexture2DOES"));
        if (m_createImage == nullptr || m_destroyImage == nullptr
            || m_imageTargetTexture == nullptr)
        {
            if (error != nullptr)
                *error = "EGL/GL image entry points missing";
            return false;
        }

        const EGLint configAttribs[] = {
            EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
            EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
            EGL_RED_SIZE, 8,
            EGL_GREEN_SIZE, 8,
            EGL_BLUE_SIZE, 8,
            EGL_ALPHA_SIZE, 8,
            EGL_NONE,
        };
        EGLint configCount = 0;
        if (!eglChooseConfig(m_eglDisplay, configAttribs, &m_eglConfig, 1, &configCount)
            || configCount == 0)
        {
            if (error != nullptr)
                *error = "eglChooseConfig failed";
            return false;
        }

        const EGLint contextAttribs[] = {
            EGL_CONTEXT_MAJOR_VERSION, 3,
            EGL_CONTEXT_MINOR_VERSION, 3,
            EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT,
            EGL_NONE,
        };
        m_eglContext = eglCreateContext(m_eglDisplay, m_eglConfig, EGL_NO_CONTEXT,
                                        contextAttribs);
        if (m_eglContext == EGL_NO_CONTEXT)
        {
            // 某些驱动不支持 profile mask，退化为不带 profile 的 3.3
            const EGLint fallbackAttribs[] = {
                EGL_CONTEXT_MAJOR_VERSION, 3,
                EGL_CONTEXT_MINOR_VERSION, 3,
                EGL_NONE,
            };
            m_eglContext = eglCreateContext(m_eglDisplay, m_eglConfig, EGL_NO_CONTEXT,
                                            fallbackAttribs);
        }
        if (m_eglContext == EGL_NO_CONTEXT)
        {
            if (error != nullptr)
                *error = "eglCreateContext failed";
            return false;
        }

        const EGLint pbufferAttribs[] = {
            EGL_WIDTH, width,
            EGL_HEIGHT, height,
            EGL_NONE,
        };
        m_eglSurface = eglCreatePbufferSurface(m_eglDisplay, m_eglConfig, pbufferAttribs);
        if (m_eglSurface == EGL_NO_SURFACE)
        {
            if (error != nullptr)
                *error = "eglCreatePbufferSurface failed";
            return false;
        }

        if (!eglMakeCurrent(m_eglDisplay, m_eglSurface, m_eglSurface, m_eglContext))
        {
            if (error != nullptr)
                *error = "eglMakeCurrent failed";
            return false;
        }

        const char* version = reinterpret_cast<const char*>(glGetString(GL_VERSION));
        if (version == nullptr)
        {
            if (error != nullptr)
                *error = "no GL context/version";
            return false;
        }
        return true;
    }

    bool probeComposite(std::string* error)
    {
        Window rootReturn = 0;
        Window parentReturn = 0;
        Window* children = nullptr;
        unsigned int childCount = 0;
        if (!XQueryTree(m_display, m_root, &rootReturn, &parentReturn, &children, &childCount))
        {
            if (error != nullptr)
                *error = "XQueryTree failed";
            return false;
        }

        bool ok = false;
        for (unsigned int i = 0; i < childCount; ++i)
        {
            if (m_excludedSubtrees.find(children[i]) != m_excludedSubtrees.end())
                continue;

            XWindowAttributes attributes;
            if (!XGetWindowAttributes(m_display, children[i], &attributes))
                continue;
            if (attributes.map_state != IsViewable || attributes.c_class != InputOutput
                || attributes.width < 2 || attributes.height < 2)
            {
                continue;
            }

            const uint64_t before = g_xErrors.load(std::memory_order_relaxed);
            const Pixmap pixmap = XCompositeNameWindowPixmap(m_display, children[i]);
            XSync(m_display, False);
            const uint64_t after = g_xErrors.load(std::memory_order_relaxed);

            if (pixmap != None && after == before)
            {
                XFreePixmap(m_display, pixmap);
                ok = true;
                break;
            }
            if (pixmap != None)
                XFreePixmap(m_display, pixmap);
        }

        if (children != nullptr)
            XFree(children);

        if (!ok)
        {
            if (error != nullptr)
                *error = "no redirected/composite windows (compositor not running?)";
            return false;
        }
        return true;
    }

    bool initGl(int width, int height, std::string* error)
    {
        m_program = linkProgram(kVertexShader, kFragmentShader);
        if (m_program == 0)
        {
            if (error != nullptr)
                *error = "shader compile/link failed";
            return false;
        }

        m_rectLocation = glGetUniformLocation(m_program, "rect");
        m_outsizeLocation = glGetUniformLocation(m_program, "outsize");
        m_textureLocation = glGetUniformLocation(m_program, "tex");

        glGenVertexArrays(1, &m_vao);
        glBindVertexArray(m_vao);

        m_slots.reserve(m_bufferCount);
        for (size_t i = 0; i < m_bufferCount; ++i)
        {
            auto slot = std::make_shared<Slot>();
            glGenTextures(1, &slot->texture);
            glBindTexture(GL_TEXTURE_2D, slot->texture);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA,
                         GL_UNSIGNED_BYTE, nullptr);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

            glGenFramebuffers(1, &slot->fbo);
            glBindFramebuffer(GL_FRAMEBUFFER, slot->fbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                                   slot->texture, 0);
            if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            {
                if (error != nullptr)
                    *error = "capture FBO incomplete";
                return false;
            }
            glBindFramebuffer(GL_FRAMEBUFFER, 0);

            const CUresult result = cuGraphicsGLRegisterImage(
                &slot->resource, slot->texture, GL_TEXTURE_2D,
                CU_GRAPHICS_REGISTER_FLAGS_READ_ONLY);
            if (result != CUDA_SUCCESS)
            {
                if (error != nullptr)
                    *error = "cuGraphicsGLRegisterImage failed";
                return false;
            }

            m_slots.push_back(std::move(slot));
        }

        return true;
    }

    bool renderFrame(GLuint fbo, std::string* error)
    {
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glViewport(0, 0, m_width, m_height);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);

        m_excludedSubtrees.clear();
        for (uint64_t excluded : capture_exclusion::snapshot())
        {
            Window current = static_cast<Window>(excluded);
            for (int depth = 0; depth < 64 && current != 0 && current != m_root; ++depth)
            {
                m_excludedSubtrees.insert(current);

                Window rootReturn = 0;
                Window parentReturn = 0;
                Window* children = nullptr;
                unsigned int childCount = 0;
                if (!XQueryTree(m_display, current, &rootReturn, &parentReturn, &children,
                                &childCount))
                {
                    break;
                }
                if (children != nullptr)
                    XFree(children);
                if (parentReturn == 0 || parentReturn == m_root)
                    break;
                current = parentReturn;
            }
        }

        glUseProgram(m_program);
        glUniform2f(m_outsizeLocation, static_cast<float>(m_width),
                    static_cast<float>(m_height));
        glUniform1i(m_textureLocation, 0);
        glActiveTexture(GL_TEXTURE0);
        glEnable(GL_BLEND);
        glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);

        int sources = 0;
        for (auto& entry : m_windows)
            entry.seen = false;

        Window rootReturn = 0;
        Window parentReturn = 0;
        Window* children = nullptr;
        unsigned int childCount = 0;

        if (!XQueryTree(m_display, m_root, &rootReturn, &parentReturn, &children, &childCount))
        {
            if (error != nullptr)
                *error = "XQueryTree failed";
            glDisable(GL_BLEND);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            return false;
        }

        // 若存在覆盖采集区域的不透明全屏窗口（锁屏/全屏应用），只绘制它及其上层窗口，
        // 跳过被完全遮挡的下层窗口，显著减少每帧的纹理绑定与 draw call。
        unsigned int startIndex = 0;
        for (unsigned int i = childCount; i-- > 0;)
        {
            if (m_excludedSubtrees.find(children[i]) != m_excludedSubtrees.end())
                continue;

            XWindowAttributes attributes;
            if (!XGetWindowAttributes(m_display, children[i], &attributes))
                continue;
            if (attributes.map_state == IsViewable && attributes.c_class == InputOutput
                && attributes.depth == 24 && attributes.x <= m_x && attributes.y <= m_y
                && attributes.x + attributes.width >= m_x + m_width
                && attributes.y + attributes.height >= m_y + m_height)
            {
                startIndex = i;
                break;
            }
        }

        for (unsigned int i = startIndex; i < childCount; ++i)
            sources += drawTree(children[i], 0);
        if (children != nullptr)
            XFree(children);

        glDisable(GL_BLEND);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glFinish();

        // 回收本帧未出现的窗口
        for (size_t i = 0; i < m_windows.size();)
        {
            if (!m_windows[i].seen)
            {
                freeWindowEntry(m_windows[i]);
                m_windows[i] = std::move(m_windows.back());
                m_windows.pop_back();
            }
            else
            {
                ++i;
            }
        }

        (void)sources;
        return true;
    }

    int drawTree(Window window, int depth)
    {
        if (depth > 64)
            return 0;

        if (capture_exclusion::contains(static_cast<uint64_t>(window)))
            return 0;

        // WM frame 是 preview client 的父窗口；frame 自身也要跳过绘制，
        // 否则会把 frame 里的 preview 内容再次合成进来。
        if (m_excludedSubtrees.find(window) != m_excludedSubtrees.end())
            return 0;

        int used = 0;
        XWindowAttributes attributes;
        if (!XGetWindowAttributes(m_display, window, &attributes))
            return 0;

        if (attributes.map_state == IsViewable
            && attributes.c_class == InputOutput
            && attributes.width >= 2 && attributes.height >= 2)
        {
            int rootX = 0;
            int rootY = 0;
            Window childReturn = 0;
            if (XTranslateCoordinates(m_display, window, m_root, 0, 0, &rootX, &rootY,
                                      &childReturn))
            {
                if (rootX + attributes.width > m_x && rootY + attributes.height > m_y
                    && rootX < m_x + m_width && rootY < m_y + m_height)
                {
                    WindowEntry* entry = getWindowEntry(window, rootX, rootY, attributes.width,
                                                        attributes.height);
                    if (entry != nullptr && entry->texture != 0)
                    {
                        glBindTexture(GL_TEXTURE_2D, entry->texture);
                        glUniform4f(m_rectLocation, static_cast<float>(entry->x - m_x),
                                    static_cast<float>(entry->y - m_y),
                                    static_cast<float>(entry->w), static_cast<float>(entry->h));
                        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
                        ++used;
                    }
                }
            }
        }

        Window rootReturn = 0;
        Window parentReturn = 0;
        Window* children = nullptr;
        unsigned int childCount = 0;
        if (XQueryTree(m_display, window, &rootReturn, &parentReturn, &children, &childCount))
        {
            for (unsigned int i = 0; i < childCount; ++i)
                used += drawTree(children[i], depth + 1);
            XFree(children);
        }
        return used;
    }

    WindowEntry* getWindowEntry(Window window, int x, int y, int w, int h)
    {
        for (auto& entry : m_windows)
        {
            if (entry.id != window)
                continue;
            entry.seen = true;
            if (entry.broken)
                return nullptr;
            if (entry.texture != 0 && (entry.w != w || entry.h != h))
                freeWindowEntry(entry);
            entry.x = x;
            entry.y = y;
            entry.w = w;
            entry.h = h;
            if (entry.texture != 0)
                return &entry;
            return createWindowEntry(entry) ? &entry : nullptr;
        }

        WindowEntry entry;
        entry.id = window;
        entry.x = x;
        entry.y = y;
        entry.w = w;
        entry.h = h;
        entry.seen = true;
        m_windows.push_back(std::move(entry));
        WindowEntry& stored = m_windows.back();
        return createWindowEntry(stored) ? &stored : nullptr;
    }

    bool createWindowEntry(WindowEntry& entry)
    {
        const uint64_t errorsBefore = g_xErrors.load(std::memory_order_relaxed);

        Pixmap pixmap = XCompositeNameWindowPixmap(m_display, entry.id);
        XSync(m_display, False);
        const uint64_t errorsAfter = g_xErrors.load(std::memory_order_relaxed);

        if (pixmap == None || errorsAfter != errorsBefore)
        {
            if (pixmap != None)
                XFreePixmap(m_display, pixmap);
            entry.broken = true;
            m_xErrors.fetch_add(errorsAfter - errorsBefore + 1, std::memory_order_relaxed);
            return false;
        }

        EGLImageKHR image = m_createImage(m_eglDisplay, EGL_NO_CONTEXT, EGL_NATIVE_PIXMAP_KHR,
                                          reinterpret_cast<EGLClientBuffer>(
                                              static_cast<uintptr_t>(pixmap)),
                                          nullptr);
        if (image == EGL_NO_IMAGE_KHR)
        {
            XFreePixmap(m_display, pixmap);
            entry.broken = true;
            return false;
        }

        GLuint texture = 0;
        glGenTextures(1, &texture);
        glBindTexture(GL_TEXTURE_2D, texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        m_imageTargetTexture(GL_TEXTURE_2D, image);
        if (glGetError() != GL_NO_ERROR)
        {
            m_destroyImage(m_eglDisplay, image);
            XFreePixmap(m_display, pixmap);
            glDeleteTextures(1, &texture);
            entry.broken = true;
            return false;
        }

        entry.pixmap = pixmap;
        entry.image = image;
        entry.texture = texture;
        return true;
    }

    void freeWindowEntry(WindowEntry& entry)
    {
        if (entry.image != EGL_NO_IMAGE_KHR && m_destroyImage != nullptr && m_eglDisplay != EGL_NO_DISPLAY)
            m_destroyImage(m_eglDisplay, entry.image);
        entry.image = EGL_NO_IMAGE_KHR;

        if (entry.pixmap != 0)
            XFreePixmap(m_display, entry.pixmap);
        entry.pixmap = 0;

        if (entry.texture != 0)
            glDeleteTextures(1, &entry.texture);
        entry.texture = 0;
    }

private:
    Display* m_display = nullptr;
    Window m_root = 0;
    int m_x = 0;
    int m_y = 0;
    int m_width = 0;
    int m_height = 0;

    int m_compositeEventBase = 0;
    int m_compositeErrorBase = 0;
    XErrorHandler m_previousErrorHandler = nullptr;

    EGLDisplay m_eglDisplay = EGL_NO_DISPLAY;
    EGLContext m_eglContext = EGL_NO_CONTEXT;
    EGLSurface m_eglSurface = EGL_NO_SURFACE;
    EGLConfig m_eglConfig = nullptr;
    PFNEGLCREATEIMAGEKHRPROC m_createImage = nullptr;
    PFNEGLDESTROYIMAGEKHRPROC m_destroyImage = nullptr;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC m_imageTargetTexture = nullptr;

    CUcontext m_cudaContext = nullptr;

    GLuint m_program = 0;
    GLuint m_vao = 0;
    GLint m_rectLocation = -1;
    GLint m_outsizeLocation = -1;
    GLint m_textureLocation = -1;

    size_t m_bufferCount;
    std::vector<std::shared_ptr<Slot>> m_slots;
    std::vector<WindowEntry> m_windows;
    std::set<Window> m_excludedSubtrees;
    std::atomic<uint64_t> m_xErrors{0};
};

} // namespace

std::unique_ptr<CaptureBackend> createXCompositeCaptureBackend(size_t buffers)
{
    return std::unique_ptr<CaptureBackend>(new XCompositeCaptureBackend(buffers));
}

} // namespace zMedia

#endif // MEDIAFILTER2_WITH_X11 && MEDIAFILTER2_WITH_CUDA
