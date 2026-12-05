#include "stdafx.h"
#include <atomic>

#include "libretro_video.h"
#include "libretro_core.h"
#include "Emu/system_config.h"

#include "Emu/RSX/GL/OpenGL.h"
#include "Emu/RSX/GL/glutils/common.h"

#include <mutex>
#include <vector>
#include <algorithm>
#include <thread>
#include <functional>

// The versions to ask for when building the RSX thread's own context, highest
// first. Not one hardcoded version: this is the context RPCS3's capability
// check reads its extension list from, and an extension promoted into core is
// no longer required to be advertised by name. A 4.3 context on Mesa therefore
// reports no direct state access at all - which reached a user as
// "GL_ARB_direct_state_access ... is required but not supported by your GPU" on
// a Radeon RX 6600. 4.5 is the real floor for this backend; the entry below it
// is there so that a refusal comes from RPCS3's own check, which names what is
// missing, rather than from a context that was never created.
struct shared_context_version { int major, minor; };
static constexpr shared_context_version kSharedContextVersions[] = {
    {4, 6}, {4, 5}, {4, 4}, {4, 3},
};

#ifdef _WIN32
#include <Windows.h>
#include <GL/gl.h>
#include <glext.h>

// WGL extension function pointers for context creation
typedef HGLRC(WINAPI* PFNWGLCREATECONTEXTATTRIBSARBPROC)(HDC hDC, HGLRC hShareContext, const int* attribList);
static PFNWGLCREATECONTEXTATTRIBSARBPROC wglCreateContextAttribsARB_ptr = nullptr;

// WGL_ARB_create_context attributes
#define WGL_CONTEXT_MAJOR_VERSION_ARB     0x2091
#define WGL_CONTEXT_MINOR_VERSION_ARB     0x2092
#define WGL_CONTEXT_FLAGS_ARB             0x2094
#define WGL_CONTEXT_PROFILE_MASK_ARB      0x9126
#define WGL_CONTEXT_CORE_PROFILE_BIT_ARB  0x00000001

// Saved context info from RetroArch's main thread
static HDC s_main_hdc = nullptr;
static HGLRC s_main_hglrc = nullptr;
static std::vector<HGLRC> s_shared_contexts;
static std::vector<HGLRC> s_available_contexts;  // Pre-created shared contexts pool
static std::mutex s_context_pool_mutex;
#endif

#if defined(__unix__) && !defined(__APPLE__)
#include <EGL/egl.h>
#include <GL/glx.h>

// RetroArch's GL context is only ever current on the frontend's video thread,
// but RSX (and the shader compiler threads) draw on their own threads. Capture
// the frontend's state in context_reset and create contexts that share its
// objects, mirroring what the WGL path above does on Windows. Without this the
// RSX thread has no current context at all, glGetIntegerv(GL_NUM_EXTENSIONS)
// returns 0, and gl::capabilities::initialize() reports every extension as
// unsupported - which reaches the user as "GL_ARB_texture_buffer_object is
// required but not supported by your GPU" on a GPU that supports it.
//
// Two window systems, because the frontend picks one and the core does not get
// a say. RetroArch on Wayland gives us an EGL context; on X11 it gives us a GLX
// one, and then eglGetCurrentContext has nothing to report - the case this file
// used to fall out of into a context-less RSX thread. Whichever one answers is
// the one used; they are never both live.
enum class shared_context_backend
{
    none,
    egl,
    glx,
};
static shared_context_backend s_context_backend = shared_context_backend::none;

static EGLDisplay s_egl_display = EGL_NO_DISPLAY;
static EGLContext s_egl_main_context = EGL_NO_CONTEXT;
static EGLConfig s_egl_config = nullptr;
static bool s_egl_have_config = false;
static std::vector<EGLContext> s_shared_egl_contexts;
// Contexts retired by delete_context(). They are destroyed later, from
// context_destroy() - see the comment there.
static std::vector<EGLContext> s_retired_egl_contexts;
static std::mutex s_egl_context_mutex;

// Every GLX 1.3 entry point has to be called through a pointer of our own, and
// this is not defensiveness - it is the only way that works here. This file
// includes RPCS3's OpenGL.h, which is GLEW, and GLEW's glxew.h #defines the
// whole GLX 1.3 API to its own function pointers (glXGetCurrentDisplay becomes
// GLXEW_GET_FUN(__glewXGetCurrentDisplay), and so on). Those pointers are null
// until glxewInit() has run, and nothing in this core runs it - so the call
// that looks like glXGetCurrentDisplay() is a jump to address 0. That is
// exactly the crash the first GLX build produced: "Segfault executing location
// 0000000000000000", on the frontend's thread, in context_reset.
//
// The GLX 1.2 functions are real symbols and can be called by name; anything
// 1.3 or newer goes through here, resolved with glXGetProcAddressARB, which is
// itself a real symbol and works before any context is current.
using glXCreateContextAttribsARB_t = GLXContext (*)(Display*, GLXFBConfig, GLXContext, Bool, const int*);
using glXGetCurrentDisplay_t = Display* (*)();
using glXQueryContext_t = int (*)(Display*, GLXContext, int, int*);
using glXChooseFBConfig_t = GLXFBConfig* (*)(Display*, int, const int*, int*);
using glXGetFBConfigAttrib_t = int (*)(Display*, GLXFBConfig, int, int*);
using glXCreatePbuffer_t = GLXPbuffer (*)(Display*, GLXFBConfig, const int*);
using glXDestroyPbuffer_t = void (*)(Display*, GLXPbuffer);
using glXMakeContextCurrent_t = Bool (*)(Display*, GLXDrawable, GLXDrawable, GLXContext);

static glXCreateContextAttribsARB_t s_glXCreateContextAttribsARB = nullptr;
static glXGetCurrentDisplay_t s_glXGetCurrentDisplay = nullptr;
static glXQueryContext_t s_glXQueryContext = nullptr;
static glXChooseFBConfig_t s_glXChooseFBConfig = nullptr;
static glXGetFBConfigAttrib_t s_glXGetFBConfigAttrib = nullptr;
static glXCreatePbuffer_t s_glXCreatePbuffer = nullptr;
static glXDestroyPbuffer_t s_glXDestroyPbuffer = nullptr;
static glXMakeContextCurrent_t s_glXMakeContextCurrent = nullptr;

#endif

LOG_CHANNEL(libretro_video_log, "LibretroVideo");

#if defined(__unix__) && !defined(__APPLE__)
template <typename T>
static bool glx_resolve(T& fn, const char* name)
{
	fn = reinterpret_cast<T>(glXGetProcAddressARB(reinterpret_cast<const GLubyte*>(name)));
	if (!fn)
		libretro_video_log.error("GLX: %s is missing from this GLX implementation.", name);
	return fn != nullptr;
}

// Resolves the set once. Everything here is GLX 1.3, which has been the
// baseline since 1998 - a failure means something is very wrong with the GLX
// on this machine, and the caller falls back to a context-less RSX thread with
// the reason in the log rather than jumping through a null pointer.
static bool glx_resolve_entry_points()
{
	static int s_resolved = -1;
	if (s_resolved >= 0)
		return s_resolved != 0;

	bool ok = true;
	ok &= glx_resolve(s_glXGetCurrentDisplay, "glXGetCurrentDisplay");
	ok &= glx_resolve(s_glXQueryContext, "glXQueryContext");
	ok &= glx_resolve(s_glXChooseFBConfig, "glXChooseFBConfig");
	ok &= glx_resolve(s_glXGetFBConfigAttrib, "glXGetFBConfigAttrib");
	ok &= glx_resolve(s_glXCreatePbuffer, "glXCreatePbuffer");
	ok &= glx_resolve(s_glXDestroyPbuffer, "glXDestroyPbuffer");
	ok &= glx_resolve(s_glXMakeContextCurrent, "glXMakeContextCurrent");
	s_resolved = ok ? 1 : 0;
	return ok;
}

static Display* s_glx_display = nullptr;
static GLXContext s_glx_main_context = nullptr;
static GLXFBConfig s_glx_fbconfig = nullptr;
static bool s_glx_have_config = false;
// GLX has no surfaceless make-current, so every context needs a drawable of its
// own: the frontend's window belongs to the video thread, and a drawable may be
// current to one thread at a time - which also rules out one shared pbuffer,
// because RSX is not the only thread that asks for a context (the pipe compiler
// takes one per thread). A 1x1 pbuffer each costs nothing; RSX renders into
// FBOs and never draws to it.
struct glx_thread_context
{
    GLXContext ctx = nullptr;
    GLXPbuffer pbuffer = 0;
};
static std::vector<glx_thread_context> s_shared_glx_contexts;
static std::vector<glx_thread_context> s_retired_glx_contexts;
static std::mutex s_glx_context_mutex;

// GLX reports context creation failures through the X error handler rather than
// through a return value, so a failed glXCreateContextAttribsARB can come back
// non-null and kill the process later. Install a handler for the length of the
// call and ask the server what it thought.
static bool s_glx_error_flag = false;
static int glx_error_handler(Display*, XErrorEvent*)
{
    s_glx_error_flag = true;
    return 0;
}

#endif

static retro_hw_get_current_framebuffer_t s_get_current_framebuffer = nullptr;
static retro_hw_get_proc_address_t s_get_proc_address = nullptr;
static std::mutex s_video_mutex;
static bool s_gl_initialized = false;

// Frame synchronization
static std::mutex s_frame_mutex;
static std::condition_variable s_frame_cv;
static std::atomic<bool> s_frame_ready{false};
static std::atomic<u64> s_frame_count{0};
static std::atomic<u64> s_last_presented_frame{0};

static std::atomic<GLsync> s_present_fence{nullptr};
static std::atomic<u64> s_present_fence_counter{0};

// Shared render texture and FBOs
// FBOs are NOT shared between GL contexts, but textures ARE.
// RSX renders to s_rsx_fbo (on RSX context) which has s_shared_texture attached.
// Main thread uses s_main_read_fbo (on main context) to read from s_shared_texture.
// retro_run then blits from s_main_read_fbo to RetroArch's actual FBO.
static GLuint s_shared_texture = 0;
static GLuint s_rsx_fbo = 0;           // FBO on RSX thread's context
static GLuint s_main_read_fbo = 0;     // FBO on main thread's context for reading shared texture
extern bool g_libretro_vulkan_hw;
static int s_shared_texture_width = 1280;
static int s_shared_texture_height = 720;
static std::atomic<bool> s_rsx_resources_created{false};
static std::atomic<bool> s_main_fbo_created{false};

// Create the shared render texture (must be called from RSX thread with its context current)
static GLuint s_depth_stencil_rb = 0;

static void create_rsx_render_resources(int width, int height)
{
    if (s_rsx_resources_created.load())
        return;

    // Create shared texture using standard GL calls
    glGenTextures(1, &s_shared_texture);
    glBindTexture(GL_TEXTURE_2D, s_shared_texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, 0);

    // Create RSX-side FBO
    glGenFramebuffers(1, &s_rsx_fbo);

    // Use traditional bind-and-attach method (more reliable than DSA)
    glBindFramebuffer(GL_FRAMEBUFFER, s_rsx_fbo);

    // Attach color texture
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_shared_texture, 0);

    // Add depth/stencil renderbuffer
    glGenRenderbuffers(1, &s_depth_stencil_rb);
    glBindRenderbuffer(GL_RENDERBUFFER, s_depth_stencil_rb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, width, height);
    glBindRenderbuffer(GL_RENDERBUFFER, 0);

    // Attach depth/stencil renderbuffer
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, s_depth_stencil_rb);

    // Unbind FBO
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    s_shared_texture_width = width;
    s_shared_texture_height = height;
    s_rsx_resources_created = true;
}

// Resize shared texture when game resolution changes (called from RSX thread)
static void resize_rsx_render_resources(int new_width, int new_height)
{
    if (new_width <= 0 || new_height <= 0)
        return;

    if (new_width == s_shared_texture_width && new_height == s_shared_texture_height)
        return;

    // Resize texture
    glBindTexture(GL_TEXTURE_2D, s_shared_texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, new_width, new_height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glBindTexture(GL_TEXTURE_2D, 0);

    // Resize depth/stencil renderbuffer
    glBindRenderbuffer(GL_RENDERBUFFER, s_depth_stencil_rb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, new_width, new_height);
    glBindRenderbuffer(GL_RENDERBUFFER, 0);

    s_shared_texture_width = new_width;
    s_shared_texture_height = new_height;

    // Mark main thread FBO as needing recreation (texture changed)
    s_main_fbo_created = false;
}

// Sizes the shared texture to the picture being presented, from the RSX
// thread. It is what the frontend is handed and what LibretroGSFrame reports as
// the window, so it has to match the picture exactly: at the 1280x720 it was
// created with, a title drawn at a higher resolution scale was shrunk back into
// it, and the frontend never saw more than 720p (NNshi). Larger than the
// picture would leave it in a corner.
void libretro_ensure_render_size(int width, int height)
{
    if (width <= 0 || height <= 0)
        return;

    if (!s_rsx_resources_created.load())
    {
        s_shared_texture_width = width;
        s_shared_texture_height = height;
        create_rsx_render_resources(width, height);
    }
    else
    {
        resize_rsx_render_resources(width, height);
    }
}

unsigned int libretro_get_rsx_fbo()
{
    // Lazy creation on first call from RSX thread
    // Use game's native resolution (1280x720) - RetroArch handles final scaling to window
    if (!s_rsx_resources_created.load())
    {
        create_rsx_render_resources(s_shared_texture_width, s_shared_texture_height);
    }
    return s_rsx_fbo;
}

unsigned int libretro_get_shared_texture()
{
    return s_shared_texture;
}

int libretro_get_shared_texture_width()
{
    return s_shared_texture_width;
}

int libretro_get_shared_texture_height()
{
    return s_shared_texture_height;
}

// Create main thread's read FBO (must be called from main thread with its context current)
static void create_main_read_fbo()
{
    if (s_main_fbo_created.load() || s_shared_texture == 0)
        return;

    // Create FBO on main thread's context
    glGenFramebuffers(1, &s_main_read_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, s_main_read_fbo);

    // Attach the shared texture (texture IS shared between contexts)
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_shared_texture, 0);

    glCheckFramebufferStatus(GL_FRAMEBUFFER);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    s_main_fbo_created = true;
}

void libretro_blit_to_frontend()
{
    if (!s_gl_initialized || !s_rsx_resources_created.load() || !s_get_current_framebuffer)
        return;

    // Lazy-create main thread's read FBO on first call
    if (!s_main_fbo_created.load())
    {
        create_main_read_fbo();
    }

    if (s_main_read_fbo == 0)
        return;

    // Get RetroArch's actual FBO
    GLuint frontend_fbo = static_cast<GLuint>(s_get_current_framebuffer());

    // Blit from main thread's read FBO (which references shared texture) to RetroArch's FBO
    // NOTE: We use s_main_read_fbo, NOT s_rsx_fbo, because FBOs are context-specific!
    glBindFramebuffer(GL_READ_FRAMEBUFFER, s_main_read_fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, frontend_fbo);

    glBlitFramebuffer(
        0, 0, s_shared_texture_width, s_shared_texture_height,  // src
        0, 0, s_shared_texture_width, s_shared_texture_height,  // dst (same size)
        GL_COLOR_BUFFER_BIT,
        GL_NEAREST
    );

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

void libretro_signal_frame_ready()
{
    {
        std::lock_guard<std::mutex> lock(s_frame_mutex);
        s_frame_ready = true;
        s_frame_count++;
    }
    s_frame_cv.notify_one();
}

bool libretro_wait_for_frame(u32 timeout_ms)
{
    std::unique_lock<std::mutex> lock(s_frame_mutex);
    if (s_frame_ready.exchange(false))
    {
        return true;
    }

    // timeout_ms=0 means wait indefinitely
    if (timeout_ms == 0)
    {
        s_frame_cv.wait(lock, []{ return s_frame_ready.load(); });
        s_frame_ready = false;
        return true;
    }

    bool result = s_frame_cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), []{ return s_frame_ready.load(); });
    if (result)
    {
        s_frame_ready = false;
    }
    return result;
}

// Check if a new frame is available (non-blocking, doesn't consume)
bool libretro_has_new_frame()
{
    return s_frame_count.load() > s_last_presented_frame.load();
}

// Mark the current frame as presented
void libretro_mark_frame_presented()
{
    s_last_presented_frame = s_frame_count.load();
}

// Clean up GL state before returning control to frontend
// Per libretro docs: "Don't leave buffers and global objects bound when calling retro_video_refresh_t"
// PERFORMANCE: Keep this minimal - only unbind what's absolutely necessary
void libretro_cleanup_gl_state()
{
    if (!s_gl_initialized)
        return;

    // CRITICAL: Unbind framebuffer so RetroArch can bind its own for presentation
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    // Unbind shader program to avoid conflicts with RetroArch's rendering
    glUseProgram(0);

    // NOTE: We intentionally do NOT unbind:
    // - VAO/VBO/buffers: RSX will rebind what it needs, unbinding is expensive
    // - Textures: 32 bind calls per frame (16 units × 2 types) is a huge waste
    // - GL state flags: RSX manages its own state, resetting is redundant
    // The previous implementation was doing 40+ GL calls per frame at 60fps = 2400+ calls/sec
    // which was a major performance bottleneck, especially on some drivers.
}

void libretro_wait_for_present_fence()
{
    if (!s_gl_initialized)
        return;

    // Take ownership of the latest fence (if any). If RSX produced multiple fences
    // since the last call, we only wait on the newest.
    GLsync fence = s_present_fence.exchange(nullptr);
    if (!fence)
        return;

    if (!glClientWaitSync || !glDeleteSync)
        return;

    // Use glClientWaitSync to actually wait for RSX GPU work to complete.
    // Use a very short timeout to avoid blocking audio/main thread
    constexpr GLuint64 timeout_ns = 1000000; // 1ms max wait
    glClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, timeout_ns);
    glDeleteSync(fence);
}

// Pre-create shared OpenGL contexts while main context is idle
// This must be called on the main thread before the context is used elsewhere
static void precreate_shared_contexts(int count)
{
#ifdef _WIN32
    if (!s_main_hdc || !s_main_hglrc || !wglCreateContextAttribsARB_ptr)
        return;

    // Temporarily unbind main context so we can share with it
    if (!wglMakeCurrent(NULL, NULL))
        return;

    for (int i = 0; i < count; i++)
    {
        HGLRC shared_ctx = nullptr;
        for (const auto& v : kSharedContextVersions)
        {
            int attribs[] = {
                WGL_CONTEXT_MAJOR_VERSION_ARB, v.major,
                WGL_CONTEXT_MINOR_VERSION_ARB, v.minor,
                WGL_CONTEXT_PROFILE_MASK_ARB, WGL_CONTEXT_CORE_PROFILE_BIT_ARB,
                0
            };

            shared_ctx = wglCreateContextAttribsARB_ptr(s_main_hdc, s_main_hglrc, attribs);
            if (shared_ctx)
                break;
        }

        if (shared_ctx)
        {
            std::lock_guard<std::mutex> lock(s_context_pool_mutex);
            s_available_contexts.push_back(shared_ctx);
        }
    }

    // Restore main context
    wglMakeCurrent(s_main_hdc, s_main_hglrc);
#endif
}

#if defined(__unix__) && !defined(__APPLE__)
// Runs on: RetroArch's video thread, from context_reset, with the frontend's
// GLX context current. The X11 half of what the EGL block below does.
static void libretro_glx_init()
{
    if (!glx_resolve_entry_points())
        return;

    s_glx_display = s_glXGetCurrentDisplay();
    s_glx_main_context = glXGetCurrentContext();

    if (!s_glx_display || !s_glx_main_context)
    {
        libretro_video_log.error("GLX: no current display/context on the video thread either; RSX will have no "
                                 "shared context and every GL capability will read as unsupported.");
        return;
    }

    s_glXCreateContextAttribsARB = reinterpret_cast<glXCreateContextAttribsARB_t>(
        glXGetProcAddressARB(reinterpret_cast<const GLubyte*>("glXCreateContextAttribsARB")));
    if (!s_glXCreateContextAttribsARB)
    {
        libretro_video_log.error("GLX: GLX_ARB_create_context is missing; a core profile context cannot be asked for.");
        return;
    }

    int screen = DefaultScreen(s_glx_display);
    int screen_of_context = 0;
    if (s_glXQueryContext(s_glx_display, s_glx_main_context, GLX_SCREEN, &screen_of_context) == Success)
        screen = screen_of_context;

    // The frontend's own config first, so the shared context matches the one
    // its objects were made on. It is only usable here if it can back a
    // pbuffer, which a window config does not have to.
    int fbconfig_id = 0;
    if (s_glXQueryContext(s_glx_display, s_glx_main_context, GLX_FBCONFIG_ID, &fbconfig_id) == Success && fbconfig_id)
    {
        const int cfg_attribs[] = { GLX_FBCONFIG_ID, fbconfig_id, None };
        int num_configs = 0;
        if (GLXFBConfig* cfgs = s_glXChooseFBConfig(s_glx_display, screen, cfg_attribs, &num_configs); cfgs)
        {
            if (num_configs > 0)
            {
                int drawable_type = 0;
                s_glXGetFBConfigAttrib(s_glx_display, cfgs[0], GLX_DRAWABLE_TYPE, &drawable_type);
                if (drawable_type & GLX_PBUFFER_BIT)
                {
                    s_glx_fbconfig = cfgs[0];
                    s_glx_have_config = true;
                }
            }
            XFree(cfgs);
        }
    }

    if (!s_glx_have_config)
    {
        // Any pbuffer-capable RGBA config on the same screen will do. Sharing
        // objects between contexts of different configs is allowed; they only
        // have to be the same renderer, which on one screen they are.
        const int cfg_attribs[] = {
            GLX_RENDER_TYPE, GLX_RGBA_BIT,
            GLX_DRAWABLE_TYPE, GLX_PBUFFER_BIT,
            None
        };
        int num_configs = 0;
        if (GLXFBConfig* cfgs = s_glXChooseFBConfig(s_glx_display, screen, cfg_attribs, &num_configs); cfgs)
        {
            if (num_configs > 0)
            {
                s_glx_fbconfig = cfgs[0];
                s_glx_have_config = true;
            }
            XFree(cfgs);
        }
    }

    if (!s_glx_have_config)
    {
        libretro_video_log.error("GLX: no pbuffer-capable framebuffer config; RSX will have no shared context.");
        return;
    }

    s_context_backend = shared_context_backend::glx;
    libretro_video_log.notice("GLX: sharing with the frontend's context (display=%p, context=%p).",
        s_glx_display, s_glx_main_context);
}
#endif

// Initialize OpenGL function pointers using libretro's get_proc_address callback
static void libretro_gl_init()
{
    if (!s_get_proc_address)
        return;

#ifdef _WIN32
    // Save the main thread's context info for creating shared contexts later
    s_main_hdc = wglGetCurrentDC();
    s_main_hglrc = wglGetCurrentContext();

    // Load wglCreateContextAttribsARB for creating shared contexts
    wglCreateContextAttribsARB_ptr = reinterpret_cast<PFNWGLCREATECONTEXTATTRIBSARBPROC>(
        s_get_proc_address("wglCreateContextAttribsARB"));

    // Load GL functions using libretro's callback instead of wglGetProcAddress
    // Use X-macro pattern with GLProcTable.h
    #define OPENGL_PROC(p, n) \
        if (!(gl##n)) { \
            gl##n = reinterpret_cast<p>(s_get_proc_address("gl" #n)); \
            if (!(gl##n)) libretro_video_log.warning("OpenGL: initialization of gl" #n " failed (may be optional)."); \
        }
    #define WGL_PROC(p, n) \
        if (!(wgl##n)) { \
            wgl##n = reinterpret_cast<p>(s_get_proc_address("wgl" #n)); \
        }
    #define OPENGL_PROC2(p, n, tn) OPENGL_PROC(p, n)
    #include "Emu/RSX/GL/GLProcTable.h"
    #undef OPENGL_PROC
    #undef OPENGL_PROC2
    #undef WGL_PROC

    // Pre-create shared contexts for RSX thread and shader compiler threads
    precreate_shared_contexts(10);
#else
    // Runs on RetroArch's video thread from context_reset, i.e. the one place
    // where the frontend's context is guaranteed to be current: grab the
    // handles the RSX thread will need to create shared contexts later.
    s_egl_display = eglGetCurrentDisplay();
    s_egl_main_context = eglGetCurrentContext();

    if (s_egl_display != EGL_NO_DISPLAY && s_egl_main_context != EGL_NO_CONTEXT)
    {
        EGLint config_id = 0;
        if (eglQueryContext(s_egl_display, s_egl_main_context, EGL_CONFIG_ID, &config_id))
        {
            const EGLint cfg_attribs[] = { EGL_CONFIG_ID, config_id, EGL_NONE };
            EGLint num_configs = 0;
            if (eglChooseConfig(s_egl_display, cfg_attribs, &s_egl_config, 1, &num_configs) && num_configs == 1)
            {
                s_egl_have_config = true;
                s_context_backend = shared_context_backend::egl;
            }
        }

        if (!s_egl_have_config)
        {
            libretro_video_log.error("EGL: could not resolve the frontend's config; RSX will have no shared context.");
        }
    }
    else
    {
        // Not an error yet: an X11 frontend has a GLX context, and EGL is
        // supposed to say nothing about it.
        libretro_video_log.notice("EGL: nothing current on the video thread; trying GLX.");
        libretro_glx_init();
    }

    // A context is current on this thread, so GLEW can resolve its entry points
    // here; the pointers it fills in are global and usable from the RSX thread.
    gl::init();
#endif
}

// Store the actual FBO dimensions from RetroArch
static int s_fbo_width = 1280;
static int s_fbo_height = 720;

int libretro_get_fbo_width() { return s_fbo_width; }
int libretro_get_fbo_height() { return s_fbo_height; }

void libretro_video_init(retro_hw_get_current_framebuffer_t get_fb, retro_hw_get_proc_address_t get_proc)
{
    std::lock_guard<std::mutex> lock(s_video_mutex);
    s_get_current_framebuffer = get_fb;
    s_get_proc_address = get_proc;

    if (!s_gl_initialized)
    {
        libretro_gl_init();
        s_gl_initialized = true;
    }

    GLint viewport[4] = {0, 0, 0, 0};
    glGetIntegerv(GL_VIEWPORT, viewport);
    if (viewport[2] > 0 && viewport[3] > 0)
    {
        s_fbo_width = viewport[2];
        s_fbo_height = viewport[3];
    }
}

void libretro_video_deinit()
{
    std::lock_guard<std::mutex> lock(s_video_mutex);
    s_get_current_framebuffer = nullptr;
    s_get_proc_address = nullptr;

#if defined(__unix__) && !defined(__APPLE__)
    // Now that the frontend is dropping the context, it is safe to destroy the
    // shared contexts retired by delete_context() (see the note there).
    std::lock_guard<std::mutex> egl_lock(s_egl_context_mutex);

    if (s_egl_display != EGL_NO_DISPLAY)
    {
        for (EGLContext ctx : s_retired_egl_contexts)
            eglDestroyContext(s_egl_display, ctx);

        for (EGLContext ctx : s_shared_egl_contexts)
            eglDestroyContext(s_egl_display, ctx);
    }

    s_retired_egl_contexts.clear();
    s_shared_egl_contexts.clear();
    s_egl_display = EGL_NO_DISPLAY;
    s_egl_main_context = EGL_NO_CONTEXT;
    s_egl_have_config = false;

    {
        std::lock_guard<std::mutex> glx_lock(s_glx_context_mutex);
        if (s_glx_display)
        {
            const auto destroy = [](const glx_thread_context& entry)
            {
                if (entry.pbuffer && s_glXDestroyPbuffer)
                    s_glXDestroyPbuffer(s_glx_display, entry.pbuffer);
                if (entry.ctx)
                    glXDestroyContext(s_glx_display, entry.ctx);
            };

            for (const auto& entry : s_retired_glx_contexts)
                destroy(entry);

            for (const auto& entry : s_shared_glx_contexts)
                destroy(entry);
        }

        s_retired_glx_contexts.clear();
        s_shared_glx_contexts.clear();
        s_glx_display = nullptr;
        s_glx_main_context = nullptr;
        s_glx_fbconfig = nullptr;
        s_glx_have_config = false;
    }

    s_context_backend = shared_context_backend::none;
    s_gl_initialized = false;
#endif
}

uintptr_t libretro_get_current_framebuffer()
{
    if (s_get_current_framebuffer)
        return s_get_current_framebuffer();
    return 0;
}

void* libretro_get_proc_address(const char* sym)
{
    if (s_get_proc_address)
        return reinterpret_cast<void*>(s_get_proc_address(sym));
    return nullptr;
}

// LibretroGSFrame implementation

LibretroGSFrame::LibretroGSFrame()
{
}

LibretroGSFrame::~LibretroGSFrame()
{
    close();
}

void LibretroGSFrame::close()
{
    m_shown = false;
}

video_renderer LibretroGSFrame::renderer() const
{
    return g_cfg.video.renderer.get();
}

void LibretroGSFrame::reset()
{
}

bool LibretroGSFrame::shown()
{
    return m_shown;
}

void LibretroGSFrame::hide()
{
    m_shown = false;
}

void LibretroGSFrame::show()
{
    m_shown = true;
}

void LibretroGSFrame::toggle_fullscreen()
{
    // Fullscreen is handled by the frontend
}

void LibretroGSFrame::delete_context(draw_context_t ctx)
{
#ifdef _WIN32
    if (ctx)
    {
        HGLRC hglrc = reinterpret_cast<HGLRC>(ctx);
        if (hglrc != s_main_hglrc)
        {
            std::lock_guard<std::mutex> lock(s_video_mutex);
            auto it = std::find(s_shared_contexts.begin(), s_shared_contexts.end(), hglrc);
            if (it != s_shared_contexts.end())
            {
                wglDeleteContext(hglrc);
                s_shared_contexts.erase(it);
            }
        }
    }
#else
    if (!ctx || ctx == reinterpret_cast<draw_context_t>(1))
        return;

    if (s_context_backend == shared_context_backend::glx)
    {
        // Retired rather than destroyed, for the reason spelled out below.
        std::lock_guard<std::mutex> lock(s_glx_context_mutex);
        GLXContext glx_ctx = reinterpret_cast<GLXContext>(ctx);
        const auto it = std::find_if(s_shared_glx_contexts.begin(), s_shared_glx_contexts.end(),
            [glx_ctx](const glx_thread_context& entry) { return entry.ctx == glx_ctx; });
        if (it != s_shared_glx_contexts.end())
        {
            s_retired_glx_contexts.push_back(*it);
            s_shared_glx_contexts.erase(it);
        }
        return;
    }

    if (s_egl_display == EGL_NO_DISPLAY)
        return;

    EGLContext egl_ctx = reinterpret_cast<EGLContext>(ctx);

    // Do NOT eglDestroyContext() here. This runs on the RSX thread while
    // Emu.Stop() is tearing the emulator down, and destroying the context from
    // under that thread wedges the shutdown: every emulation thread is gone but
    // the join never completes, leaving RetroArch on a frozen frame. Retire the
    // context instead and destroy it in context_destroy(), which the frontend
    // calls on its own thread once the context is really going away.
    std::lock_guard<std::mutex> lock(s_egl_context_mutex);
    if (auto it = std::find(s_shared_egl_contexts.begin(), s_shared_egl_contexts.end(), egl_ctx);
        it != s_shared_egl_contexts.end())
    {
        s_shared_egl_contexts.erase(it);
        s_retired_egl_contexts.push_back(egl_ctx);
    }
#endif
}

draw_context_t LibretroGSFrame::make_context()
{
#ifdef _WIN32
    // Try to get a pre-created shared context from the pool
    {
        std::lock_guard<std::mutex> lock(s_context_pool_mutex);
        if (!s_available_contexts.empty())
        {
            HGLRC ctx = s_available_contexts.back();
            s_available_contexts.pop_back();
            s_shared_contexts.push_back(ctx);
            m_context = reinterpret_cast<draw_context_t>(ctx);
            return m_context;
        }
    }

    if (!s_main_hdc || !s_main_hglrc)
        return nullptr;

    HGLRC shared_context = nullptr;

    if (wglCreateContextAttribsARB_ptr)
    {
        for (const auto& v : kSharedContextVersions)
        {
            int attribs[] = {
                WGL_CONTEXT_MAJOR_VERSION_ARB, v.major,
                WGL_CONTEXT_MINOR_VERSION_ARB, v.minor,
                WGL_CONTEXT_PROFILE_MASK_ARB, WGL_CONTEXT_CORE_PROFILE_BIT_ARB,
                0
            };

            shared_context = wglCreateContextAttribsARB_ptr(s_main_hdc, s_main_hglrc, attribs);
            if (!shared_context)
                shared_context = wglCreateContextAttribsARB_ptr(s_main_hdc, nullptr, attribs);
            if (shared_context)
                break;
        }
    }

    if (!shared_context)
        shared_context = wglCreateContext(s_main_hdc);

    if (shared_context)
    {
        std::lock_guard<std::mutex> lock(s_context_pool_mutex);
        s_shared_contexts.push_back(shared_context);
        m_context = reinterpret_cast<draw_context_t>(shared_context);
        return m_context;
    }

    return nullptr;
#else
    if (s_context_backend == shared_context_backend::egl && s_egl_have_config)
    {
        eglBindAPI(EGL_OPENGL_API);

        // Highest first: this context reads the extension list RPCS3's
        // capability check is built from, so asking for 4.3 here hides direct
        // state access no matter what the frontend's own context is.
        for (const auto& v : kSharedContextVersions)
        {
            const EGLint attribs[] = {
                EGL_CONTEXT_MAJOR_VERSION, v.major,
                EGL_CONTEXT_MINOR_VERSION, v.minor,
                EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT,
                EGL_NONE
            };

            if (EGLContext ctx = eglCreateContext(s_egl_display, s_egl_config, s_egl_main_context, attribs);
                ctx != EGL_NO_CONTEXT)
            {
                libretro_video_log.notice("EGL: RSX context created at GL %d.%d.", v.major, v.minor);
                std::lock_guard<std::mutex> lock(s_egl_context_mutex);
                s_shared_egl_contexts.push_back(ctx);
                m_context = reinterpret_cast<draw_context_t>(ctx);
                return m_context;
            }
        }

        libretro_video_log.error("EGL: eglCreateContext failed for every version (0x%x); falling back to a "
                                 "context-less RSX thread.", eglGetError());
    }
    else if (s_context_backend == shared_context_backend::glx && s_glx_have_config)
    {
        // Held across the whole thing, not just the bookkeeping: the X error
        // handler is process-wide, and this is called from the RSX thread and
        // from every pipe compiler thread. Two of them swapping the handler at
        // once would lose the answer to "did the server accept this context".
        std::lock_guard<std::mutex> lock(s_glx_context_mutex);

        for (const auto& v : kSharedContextVersions)
        {
            const int attribs[] = {
                GLX_CONTEXT_MAJOR_VERSION_ARB, v.major,
                GLX_CONTEXT_MINOR_VERSION_ARB, v.minor,
                GLX_CONTEXT_PROFILE_MASK_ARB, GLX_CONTEXT_CORE_PROFILE_BIT_ARB,
                None
            };

            s_glx_error_flag = false;
            XErrorHandler old_handler = XSetErrorHandler(glx_error_handler);
            GLXContext ctx = s_glXCreateContextAttribsARB(s_glx_display, s_glx_fbconfig, s_glx_main_context,
                True, attribs);
            XSync(s_glx_display, False);
            XSetErrorHandler(old_handler);

            if (ctx && !s_glx_error_flag)
            {
                const int pbuffer_attribs[] = { GLX_PBUFFER_WIDTH, 1, GLX_PBUFFER_HEIGHT, 1, None };
                s_glx_error_flag = false;
                old_handler = XSetErrorHandler(glx_error_handler);
                GLXPbuffer pbuffer = s_glXCreatePbuffer(s_glx_display, s_glx_fbconfig, pbuffer_attribs);
                XSync(s_glx_display, False);
                XSetErrorHandler(old_handler);

                if (!pbuffer || s_glx_error_flag)
                {
                    libretro_video_log.error("GLX: the context was created but its 1x1 pbuffer was not; there is "
                                             "nothing to make it current on.");
                    glXDestroyContext(s_glx_display, ctx);
                    break;
                }

                libretro_video_log.notice("GLX: context created at GL %d.%d.", v.major, v.minor);
                s_shared_glx_contexts.push_back({ ctx, pbuffer });
                m_context = reinterpret_cast<draw_context_t>(ctx);
                return m_context;
            }

            if (ctx)
                glXDestroyContext(s_glx_display, ctx);
        }

        libretro_video_log.error("GLX: could not create a shared context at any version; falling back to a "
                                 "context-less RSX thread.");
    }

    m_context = reinterpret_cast<draw_context_t>(1);
    return m_context;
#endif
}

void LibretroGSFrame::set_current(draw_context_t ctx)
{
#ifdef _WIN32
    if (ctx && s_main_hdc)
    {
        HGLRC hglrc = reinterpret_cast<HGLRC>(ctx);
        wglMakeCurrent(s_main_hdc, hglrc);
    }
#else
    // The dummy handle from the fallback path is not a real context.
    if (!ctx || ctx == reinterpret_cast<draw_context_t>(1))
        return;

    if (s_context_backend == shared_context_backend::glx)
    {
        GLXContext glx_ctx = reinterpret_cast<GLXContext>(ctx);
        GLXPbuffer pbuffer = 0;
        {
            std::lock_guard<std::mutex> lock(s_glx_context_mutex);
            for (const auto& entry : s_shared_glx_contexts)
            {
                if (entry.ctx == glx_ctx)
                {
                    pbuffer = entry.pbuffer;
                    break;
                }
            }
        }

        if (!pbuffer)
        {
            libretro_video_log.error("GLX: no drawable for this context; it was never created here.");
            return;
        }

        // Current on this context's own 1x1 pbuffer rather than the frontend's
        // window, which belongs to the video thread. RSX draws into FBOs, so
        // what the drawable is never matters.
        if (!s_glXMakeContextCurrent(s_glx_display, pbuffer, pbuffer, glx_ctx))
        {
            libretro_video_log.error("GLX: glXMakeContextCurrent failed.");
        }
        return;
    }

    if (s_egl_display == EGL_NO_DISPLAY)
        return;

    eglBindAPI(EGL_OPENGL_API);

    // Surfaceless: RSX renders into FBOs and the frontend does the presenting.
    if (!eglMakeCurrent(s_egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, reinterpret_cast<EGLContext>(ctx)))
    {
        libretro_video_log.error("EGL: eglMakeCurrent failed (0x%x).", eglGetError());
    }
#endif
}

void LibretroGSFrame::flip(draw_context_t ctx, bool skip_frame)
{
    (void)ctx;
    if (skip_frame)
        return;

    if (glFenceSync && glDeleteSync)
    {
        GLsync fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        glFlush();

        GLsync old = s_present_fence.exchange(fence);
        if (old)
            glDeleteSync(old);
    }

    // RSX uses double-buffering and calls flip() twice per frame
    // Only signal frame ready every other flip to maintain proper 60fps pacing
    static thread_local u64 tl_flip_count = 0;
    tl_flip_count++;

    if ((tl_flip_count % 2) == 0)
        libretro_signal_frame_ready();
}

void LibretroGSFrame::update_dimensions_from_fbo()
{
    // This is intentionally empty - we use the fixed dimensions from retro_get_system_av_info()
    // RetroArch handles scaling from our base resolution (1280x720) to the actual window size
    // Querying the viewport here would get RSX's internal viewport, not RetroArch's window size
}

void LibretroGSFrame::set_dimensions(int w, int h)
{
    if (w > 0 && h > 0)
    {
        m_width = w;
        m_height = h;
    }
}

// With the Vulkan hardware context the frontend is handed the swapchain image,
// which the renderer sizes after the window this frame reports. There is no
// shared GL texture to take the size from, so the renderer sets it to the
// picture it presents (VKPresent, libretro_set_vk_frame_size): at the 1280x720
// it started with, a title drawn at 200% was shrunk back to 720p (NNshi).
// Until the first picture says otherwise, the size is 720p at the Resolution
// Scale setting: what is drawn before the game's first flip - the shader and
// PPU compilation progress - was drawn at 1280x720 and blown up, blurry, at
// 200% and up (NNshi).
static std::atomic<int> s_vk_frame_width{0};
static std::atomic<int> s_vk_frame_height{0};

static int libretro_vk_start_size(int base)
{
    return static_cast<int>(static_cast<u64>(base) * g_cfg.video.resolution_scale_percent / 100);
}

void libretro_set_vk_frame_size(int width, int height)
{
    if (width > 0 && height > 0)
    {
        s_vk_frame_width = width;
        s_vk_frame_height = height;
    }
}

int LibretroGSFrame::client_width()
{
    if (g_libretro_vulkan_hw)
        return s_vk_frame_width ? s_vk_frame_width.load() : libretro_vk_start_size(1280);
    // Use shared texture size - RSX renders at game native resolution
    // RetroArch handles scaling from our output to window size
    return libretro_get_shared_texture_width();
}

int LibretroGSFrame::client_height()
{
    if (g_libretro_vulkan_hw)
        return s_vk_frame_height ? s_vk_frame_height.load() : libretro_vk_start_size(720);
    // Use shared texture size - RSX renders at game native resolution
    // RetroArch handles scaling from our output to window size
    return libretro_get_shared_texture_height();
}

f64 LibretroGSFrame::client_display_rate()
{
    // Standard 60Hz, frontend may override
    return 60.0;
}

bool LibretroGSFrame::has_alpha()
{
    return false;
}

display_handle_t LibretroGSFrame::handle() const
{
#ifdef _WIN32
    return nullptr;
#else
    return {};
#endif
}

bool LibretroGSFrame::can_consume_frame() const
{
    return true;
}

// The most recent frame handed over by the renderer, when the core is running
// without a hardware context. Written on the RSX thread, read in retro_run, so
// it is swapped under a lock rather than copied.
namespace
{
    std::mutex s_sw_frame_mutex;
    std::vector<u8> s_sw_frame;
    u32 s_sw_frame_pitch = 0;
    u32 s_sw_frame_width = 0;
    u32 s_sw_frame_height = 0;
    bool s_sw_frame_is_new = false;

    // The frame retro_run last handed to the frontend. The frontend reads it
    // after the lock is gone - and again, from its frame cache, whenever it
    // redraws a duplicated or paused frame - so it must stay alive until the
    // next take, not only until the renderer delivers another one.
    std::vector<u8> s_sw_frame_shown;

    // Every frame the renderer handed over, for the stall report in retro_run.
    std::atomic<u64> s_sw_frames_presented{0};
}

u64 libretro_sw_frames_presented()
{
    return s_sw_frames_presented.load();
}

void LibretroGSFrame::present_frame(std::vector<u8>&& data, u32 pitch, u32 width, u32 height, bool is_bgra) const
{
    // XRGB8888 in libretro terms is B,G,R,X in memory, which is what
    // VK_FORMAT_B8G8R8A8_UNORM already gives us. Anything else would need
    // swizzling, and rather than do it wrong quietly, drop the frame and say so
    // once - the renderer is not configured the way this path expects.
    if (!is_bgra)
    {
        static bool warned = false;
        if (!warned)
        {
            warned = true;
            rsx_log.error("libretro: software present got a non-BGRA frame, dropping it");
        }
        return;
    }

    s_sw_frames_presented++;

    std::lock_guard lock(s_sw_frame_mutex);
    s_sw_frame = std::move(data);
    s_sw_frame_pitch = pitch;
    s_sw_frame_width = width;
    s_sw_frame_height = height;
    s_sw_frame_is_new = true;
}

bool libretro_take_software_frame(const void** data, u32* width, u32* height, u32* pitch)
{
    std::lock_guard lock(s_sw_frame_mutex);
    if (!s_sw_frame_is_new || s_sw_frame.empty())
        return false;
    s_sw_frame_is_new = false;
    // Swapped out rather than pointed into: present_frame() replaces
    // s_sw_frame on the RSX thread, which would free the pixels while the
    // frontend is still copying them.
    s_sw_frame_shown.swap(s_sw_frame);
    *data = s_sw_frame_shown.data();
    *width = s_sw_frame_width;
    *height = s_sw_frame_height;
    *pitch = s_sw_frame_pitch;
    return true;
}

void LibretroGSFrame::take_screenshot(std::vector<u8>&& sshot_data, u32 sshot_width, u32 sshot_height, bool is_bgra)
{
    // Screenshots can be handled by the frontend
    (void)sshot_data;
    (void)sshot_width;
    (void)sshot_height;
    (void)is_bgra;
}
