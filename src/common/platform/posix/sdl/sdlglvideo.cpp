/*
** sdlglvideo.cpp
**
**
**
**---------------------------------------------------------------------------
**
** Copyright 2005-2016 Marisa Heit
** Copyright 2005-2016 Christoph Oelckers
** Copyright 2017-2025 GZDoom Maintainers and Contributors
** Copyright 2025-2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
** Code written prior to 2026 is also licensed under:
**
** SPDX-License-Identifier: BSD-3-Clause
**
**---------------------------------------------------------------------------
**
*/

// HEADER FILES ------------------------------------------------------------

#include <SDL2/SDL.h>

#ifdef HAVE_VULKAN
#include <SDL2/SDL_vulkan.h>
#include <zvulkan/vulkanbuilders.h>
#include <zvulkan/vulkandevice.h>
#include <zvulkan/vulkaninstance.h>
#include <zvulkan/vulkansurface.h>
#endif

#include "basics.h"
#include "c_dispatch.h"
#include "gl_framebuffer.h"
#include "gl_sysfb.h"
#include "i_soundinternal.h"
#include "i_video.h"
#include "m_argv.h"
#include "printf.h"
#include "v_video.h"
#include "version.h"

#ifdef HAVE_GLES2
#include "gles_framebuffer.h"
#endif

#ifdef HAVE_VULKAN
#include "vulkan/system/vk_renderdevice.h"
#endif

#ifdef ANDROID
#include "gles_system.h"
#include "AngleShaderCache.h"
#include "SwappyController.h"
#endif

// MACROS ------------------------------------------------------------------

// TYPES -------------------------------------------------------------------

// PUBLIC FUNCTION PROTOTYPES ----------------------------------------------

// PRIVATE FUNCTION PROTOTYPES ---------------------------------------------

// EXTERNAL DATA DECLARATIONS ----------------------------------------------

#if ANDROID
// (atomics: the launcher sets them through JNA from its own thread)
std::atomic<int> harm_gl_es{HARM_GL_ES_GLES2};
static std::atomic<bool> g_useOpenGLES{true};
#endif

extern IVideo *Video;

EXTERN_CVAR (Int, vid_adapter)
EXTERN_CVAR (Int, vid_displaybits)
EXTERN_CVAR (Int, vid_defwidth)
EXTERN_CVAR (Int, vid_defheight)
EXTERN_CVAR (Bool, cl_capfps)
EXTERN_CVAR(Bool, vk_debug)
EXTERN_FARG(glversion);
EXTERN_CVAR(Int, gl_max_transfer_threads)
EXTERN_CVAR(Int, gl_multisample)
EXTERN_CVAR(Float, vid_gamma)
EXTERN_CVAR(Float, vid_contrast)
EXTERN_CVAR(Float, vid_saturation)
EXTERN_CVAR(Float, vid_i_blackpoint)
EXTERN_CVAR(Float, vid_i_whitepoint)
extern int WindowSamples;	// v_framebuffer.cpp

// PUBLIC DATA DEFINITIONS -------------------------------------------------

CUSTOM_CVAR(Bool, gl_debug, false, CVAR_ARCHIVE | CVAR_GLOBALCONFIG | CVAR_NOINITCALL)
{
	Printf("This won't take effect until " GAMENAME " is restarted.\n");
}
CUSTOM_CVAR(Bool, gl_es, false, CVAR_ARCHIVE | CVAR_GLOBALCONFIG | CVAR_NOINITCALL)
{
	Printf("This won't take effect until " GAMENAME " is restarted.\n");
}

CUSTOM_CVAR(String, vid_sdl_render_driver, "", CVAR_ARCHIVE | CVAR_GLOBALCONFIG | CVAR_NOINITCALL)
{
	Printf("This won't take effect until " GAMENAME " is restarted.\n");
}

CCMD(vid_list_sdl_render_drivers)
{
	for (int i = 0; i < SDL_GetNumRenderDrivers(); ++i)
	{
		SDL_RendererInfo info;
		if (SDL_GetRenderDriverInfo(i, &info) == 0)
			Printf("%s\n", info.name);
	}
}

// PRIVATE DATA DEFINITIONS ------------------------------------------------

namespace Priv
{
	SDL_Window *window;
	bool vulkanEnabled;
	bool softpolyEnabled;
	bool fullscreenSwitch;
	int numberOfDisplays;
	SDL_Rect* displayBounds = nullptr;

	void updateDisplayInfo()
	{
		Priv::numberOfDisplays = SDL_GetNumVideoDisplays();
		if (Priv::numberOfDisplays <= 0) {
			Printf("%sWrong number of displays detected.\n", TEXTCOLOR_BOLD);
			return;
		}
		Printf("Number of detected displays %d .\n", Priv::numberOfDisplays);

		if (Priv::displayBounds != nullptr) {
			free(Priv::displayBounds);
		}
		Priv::displayBounds = (SDL_Rect*) calloc(Priv::numberOfDisplays, sizeof(SDL_Rect));

		for (int i=0; i < Priv::numberOfDisplays; i++) {
			if (0 != SDL_GetDisplayBounds(i, &Priv::displayBounds[i])) {
				Printf("%sError getting display %d size: %s\n", TEXTCOLOR_BOLD, i, SDL_GetError());
				if (i == 0) {
					free(Priv::displayBounds);
					displayBounds = nullptr;
				}
				Priv::numberOfDisplays = i;
				return;
			}
		}
	}

	void CreateWindow(uint32_t extraFlags)
	{
		assert(Priv::window == nullptr);

		// Get displays and default display size
		updateDisplayInfo();
#ifndef ANDROID
		// TODO control better when updateDisplayInfo fails
		SDL_Rect* bounds = &displayBounds[vid_adapter % numberOfDisplays];

		if (win_w <= 0 || win_h <= 0)
		{
			win_w = bounds->w * 8 / 10;
			win_h = bounds->h * 8 / 10;
		}

		int xWindowPos = (win_x <= 0) ? SDL_WINDOWPOS_CENTERED_DISPLAY(vid_adapter) : win_x;
		int yWindowPos = (win_y <= 0) ? SDL_WINDOWPOS_CENTERED_DISPLAY(vid_adapter) : win_y;
		Printf("Creating window [%dx%d] on adapter %d\n", (*win_w), (*win_h), (*vid_adapter));

		FString caption;
		caption.Format(GAMENAME " %s (%s)", GetVersionString(), GetGitTime());

		SDL_GL_SetAttribute(SDL_GL_SHARE_WITH_CURRENT_CONTEXT, 1);

		const uint32_t windowFlags = (win_maximized ? SDL_WINDOW_MAXIMIZED : 0) | SDL_WINDOW_RESIZABLE | extraFlags;
		Priv::window = SDL_CreateWindow(caption.GetChars(), xWindowPos, yWindowPos, win_w, win_h, windowFlags);

		if (Priv::window != nullptr)
		{
			SDL_version sdlver;
			SDL_GetVersion(&sdlver);
			// Enforce minimum size limit
			SDL_SetWindowMinimumSize(Priv::window, VID_MIN_WIDTH, VID_MIN_HEIGHT);
			// Tell SDL to start sending text input on Wayland if it's on affected versions.
			if (strncasecmp(SDL_GetCurrentVideoDriver(), "wayland", 7) == 0 && sdlver.major == 2 && sdlver.minor == 0 && sdlver.patch < 18)
				SDL_StartTextInput();
		}
#else
        vid_fullscreen = true;
        FString caption;
        caption.Format(GAMENAME " %s (%s)", GetVersionString(), GetGitTime());
        Priv::window = SDL_CreateWindow(caption.GetChars(), 0, 0, 0, 0, extraFlags);

        int windowWidth, windowHeight;
        SDL_GL_GetDrawableSize(Priv::window, &windowWidth, &windowHeight);

        win_w = windowWidth;
        win_h = windowHeight;
#endif
	}

	void DestroyWindow()
	{
		assert(Priv::window != nullptr);

		SDL_DestroyWindow(Priv::window);
		Priv::window = nullptr;

		if (Priv::displayBounds != nullptr) {
			free(Priv::displayBounds);
			Priv::displayBounds = nullptr;
		}
	}

	void SetupPixelFormat(int multisample, const int *glver)
	{
		SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
		SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);
		SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
		if (multisample > 0) {
			SDL_GL_SetAttribute(SDL_GL_MULTISAMPLEBUFFERS, 1);
			SDL_GL_SetAttribute(SDL_GL_MULTISAMPLESAMPLES, multisample);
		}
#ifndef ANDROID
		if (gl_debug)
			SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_DEBUG_FLAG);

		if (gl_es)
		{
			SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
			SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
			SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
		}
		else if (glver[0] > 2)
		{
			SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
			SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, glver[0]);
			SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, glver[1]);
		}
		else
		{
			SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_COMPATIBILITY);
			SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
			SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
		}
#else
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
        // Robust buffer access (EGL_EXT_create_context_robustness): a buffer read out of range
        // returns zeros instead of faulting the GPU job. On Mali a faulted job drops the frame
        // (fences signaled with -EFAULT, black or garbage on screen); ANGLE's Vulkan backend
        // already renders with robust buffer access. SDL creates the context without it if the
        // driver refuses it.
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_ROBUST_ACCESS_FLAG);
        if (g_useOpenGLES) {
            if (USING_GLES_2) {
                SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
                SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
            } else {
                // GLES 3 (and automatic): OpenGL ES 3.2 - GLSL ES 3.20, vertex attrib binding, base vertex draws
                SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
                SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 2);
            }
        } else {
            // GL renderer: OpenGL ES 3.2 and nothing below it (gl_LoadExtensions refuses less):
            // GLSL ES 3.20, vertex attrib binding, base vertex draws
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 2);
        }
#endif
	}
}


CUSTOM_CVAR(Int, vid_adapter, 0, CVAR_ARCHIVE | CVAR_GLOBALCONFIG | CVAR_NOINITCALL)
{
#ifndef ANDROID
  if (Priv::window != nullptr) {
		// Get displays and default display size
		Priv::updateDisplayInfo();

	int display = (*self) % Priv::numberOfDisplays;

		// TODO control better when updateDisplayInfo fails
		SDL_Rect* bounds = &Priv::displayBounds[vid_adapter % Priv::numberOfDisplays];

		if (win_w <= 0 || win_h <= 0)
		{
			win_w = bounds->w * 8 / 10;
			win_h = bounds->h * 8 / 10;
		}
		// Forces to set to the ini this vars to -1, so +vid_adapter keeps working the next time that the game it's launched
		win_x = -1;
		win_y = -1;

		if ((SDL_GetWindowFlags(Priv::window) & SDL_WINDOW_FULLSCREEN_DESKTOP) != 0) {

			// TODO This not works. For some reason keeps stuck on the previus screen
			/*
			SDL_DisplayMode currentDisplayMode;
			SDL_GetWindowDisplayMode(Priv::window, &currentDisplayMode);
			currentDisplayMode.w = win_w;
			currentDisplayMode.h = win_h;
			if ( 0 != SDL_SetWindowDisplayMode(Priv::window, &currentDisplayMode)) {
				Printf("A problem occured trying to change of display %s\n", SDL_GetError());
			}
			*/

			// TODO This workaround also isn't working
			/*
			SDL_SetWindowFullscreen(Priv::window, 0);
			SDL_SetWindowSize(Priv::window, win_w, win_h);
			SDL_SetWindowPosition(Priv::window, bounds->x , bounds->y);
			SDL_SetWindowFullscreen(Priv::window, SDL_WINDOW_FULLSCREEN_DESKTOP);
			*/
			Printf("Changing adapter on fullscreen, isn't full supported by SDL. Instead try to switch to windowed mode, change the adapter and then switch again to fullscreen.\n");

		} else {
			SDL_SetWindowSize(Priv::window, win_w, win_h);
			SDL_SetWindowPosition(Priv::window, SDL_WINDOWPOS_CENTERED_DISPLAY(display), SDL_WINDOWPOS_CENTERED_DISPLAY(display));
		}

	display = SDL_GetWindowDisplayIndex(Priv::window);
	if (display >= 0) {
			Printf("New display is %d\n", display );
		} else {
			Printf("A problem occured trying to change of display %s\n", SDL_GetError());
		}
  }
#endif
}

class SDLVideo : public IVideo
{
public:
	SDLVideo ();
	~SDLVideo ();

	void DumpAdapters();
	void DumpAdapters(TArray<FString>& ar);

	DFrameBuffer *CreateFrameBuffer ();

private:
#ifdef HAVE_VULKAN
	std::shared_ptr<VulkanSurface> surface;
#endif
};

// CODE --------------------------------------------------------------------

#ifdef HAVE_VULKAN
void I_GetVulkanDrawableSize(int *width, int *height)
{
	assert(Priv::vulkanEnabled);
	assert(Priv::window != nullptr);
	SDL_Vulkan_GetDrawableSize(Priv::window, width, height);
}

bool I_GetVulkanPlatformExtensions(unsigned int *count, const char **names)
{
	assert(Priv::vulkanEnabled);
	assert(Priv::window != nullptr);
	return SDL_Vulkan_GetInstanceExtensions(Priv::window, count, names) == SDL_TRUE;
}

bool I_CreateVulkanSurface(VkInstance instance, VkSurfaceKHR *surface)
{
	assert(Priv::vulkanEnabled);
	assert(Priv::window != nullptr);
	return SDL_Vulkan_CreateSurface(Priv::window, instance, surface) == SDL_TRUE;
}
#endif


SDLVideo::SDLVideo ()
{
	if (SDL_Init(SDL_INIT_VIDEO) < 0)
	{
		fprintf(stderr, "Video initialization failed: %s\n", SDL_GetError());
		return;
	}

	// Fail gracefully if we somehow reach here after linking against a SDL2 library older than 2.0.6.
	if (!SDL_VERSION_ATLEAST(2, 0, 6))
	{
		I_FatalError("Only SDL 2.0.6 or later is supported.");
	}

#ifdef HAVE_VULKAN
	Priv::vulkanEnabled = vid_preferbackend == BACKEND_VULKAN;

	if (Priv::vulkanEnabled)
	{
		Priv::CreateWindow(SDL_WINDOW_VULKAN | SDL_WINDOW_HIDDEN | (vid_fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0));

		if (Priv::window == nullptr)
		{
			Priv::vulkanEnabled = false;
		}
	}
#endif
}

SDLVideo::~SDLVideo ()
{
#ifdef HAVE_VULKAN
	surface.reset();
#endif
}

void SDLVideo::DumpAdapters()
{
	Priv::updateDisplayInfo();
  for (int i=0; i < Priv::numberOfDisplays; i++) {
	Printf("%s%d. [%dx%d @ (%d,%d)]\n",
		vid_adapter == i ? TEXTCOLOR_BOLD : "",
		i,
		Priv::displayBounds[i].w,
		Priv::displayBounds[i].h,
		Priv::displayBounds[i].x,
		Priv::displayBounds[i].y
	  );
  }
}

void SDLVideo::DumpAdapters(TArray<FString>& ar) {
	Priv::updateDisplayInfo();
	for (int i = 0; i < Priv::numberOfDisplays; i++) {
		FString s;
		s.Format("%d. [%dx%d @ (%d,%d)]\n",
			i,
			Priv::displayBounds[i].w,
			Priv::displayBounds[i].h,
			Priv::displayBounds[i].x,
			Priv::displayBounds[i].y
		);
		ar.Push(s);
	}
}


DFrameBuffer *SDLVideo::CreateFrameBuffer ()
{
	SystemBaseFrameBuffer *fb = nullptr;

	// first try Vulkan, if that fails OpenGL
#ifdef HAVE_VULKAN
	if (Priv::vulkanEnabled)
	{
		try
		{
			unsigned int count = 64;
			const char* names[64];
			if (!I_GetVulkanPlatformExtensions(&count, names))
				VulkanError("I_GetVulkanPlatformExtensions failed");

			VulkanInstanceBuilder builder;
			builder.DebugLayer(vk_debug);
			for (unsigned int i = 0; i < count; i++)
				builder.RequireExtension(names[i]);
			auto instance = builder.Create();

			VkSurfaceKHR surfacehandle = nullptr;
			if (!I_CreateVulkanSurface(instance->Instance, &surfacehandle))
				VulkanError("I_CreateVulkanSurface failed");

			surface = std::make_shared<VulkanSurface>(instance, surfacehandle);

			fb = new VulkanRenderDevice(nullptr, vid_fullscreen, surface);
		}
		catch (CVulkanError const &error)
		{
			if (Priv::window != nullptr)
			{
				Priv::DestroyWindow();
			}

			Printf(TEXTCOLOR_RED "Initialization of Vulkan failed: %s\n", error.what());
			Priv::vulkanEnabled = false;
		}
	}
#endif

	if (fb == nullptr)
	{
#ifdef HAVE_GLES2
		if (vid_preferbackend != BACKEND_OPENGL)
			fb = new OpenGLESRenderer::OpenGLFrameBuffer(0, true);
		else
#endif
			fb = new OpenGLRenderer::OpenGLFrameBuffer(0, true);
	}

	return fb;
}


IVideo *gl_CreateVideo()
{
	return new SDLVideo();
}


// FrameBuffer Implementation -----------------------------------------------

SystemBaseFrameBuffer::SystemBaseFrameBuffer (void *, bool fullscreen)
: DFrameBuffer (vid_defwidth, vid_defheight)
{
}

int SystemBaseFrameBuffer::GetClientWidth()
{
	int width = 0;


#ifdef HAVE_VULKAN
	assert(Priv::vulkanEnabled);
	SDL_Vulkan_GetDrawableSize(Priv::window, &width, nullptr);
#endif

	return width;
}

int SystemBaseFrameBuffer::GetClientHeight()
{
	int height = 0;

#ifdef HAVE_VULKAN
	assert(Priv::vulkanEnabled);
	SDL_Vulkan_GetDrawableSize(Priv::window, nullptr, &height);
#endif

	return height;
}

bool SystemBaseFrameBuffer::IsFullscreen ()
{
#ifdef ANDROID
    return true;
#else
	return (SDL_GetWindowFlags(Priv::window) & SDL_WINDOW_FULLSCREEN_DESKTOP) != 0;
#endif
}

void SystemBaseFrameBuffer::ToggleFullscreen(bool yes)
{
#ifndef ANDROID
	SDL_ShowWindow(Priv::window);
	SDL_SetWindowFullscreen(Priv::window, yes ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
	if ( !yes )
	{
		if ( !Priv::fullscreenSwitch )
		{
			Priv::fullscreenSwitch = true;
			vid_fullscreen = false;
		}
		else
		{
			Priv::fullscreenSwitch = false;
			SetWindowSize(win_w, win_h);
		}
	}
#endif
}

void SystemBaseFrameBuffer::SetWindowSize(int w, int h)
{
#ifndef ANDROID
	if (w < VID_MIN_WIDTH || h < VID_MIN_HEIGHT)
	{
		w = VID_MIN_WIDTH;
		h = VID_MIN_HEIGHT;
	}
	win_w = w;
	win_h = h;
	if (vid_fullscreen)
	{
		vid_fullscreen = false;
	}
	else
	{
		win_maximized = false;
		SDL_SetWindowSize(Priv::window, w, h);
		SDL_SetWindowPosition(Priv::window, SDL_WINDOWPOS_CENTERED_DISPLAY(vid_adapter), SDL_WINDOWPOS_CENTERED_DISPLAY(vid_adapter));
		SetSize(GetClientWidth(), GetClientHeight());
		int x, y;
		SDL_GetWindowPosition(Priv::window, &x, &y);
		win_x = x;
		win_y = y;

	}
#endif
}


SystemGLFrameBuffer::SystemGLFrameBuffer(void *hMonitor, bool fullscreen)
: SystemBaseFrameBuffer(hMonitor, fullscreen)
{
	// NOTE: Core profiles were added with GL 3.2, so there's no sense trying
	// to set core 3.1 or 3.0. We could try a forward-compatible context
	// instead, but that would be too restrictive (w.r.t. shaders).
	static const int glvers[][2] = {
		{ 4, 6 }, { 4, 5 }, { 4, 4 }, { 4, 3 }, { 4, 2 }, { 4, 1 }, { 4, 0 },
		{ 3, 3 }, { 3, 2 }, { 2, 0 },
		{ 0, 0 },
	};
	int glveridx = 0;
	int i;

	const char *version = Args->CheckValue(FArg_glversion);
	if (version != NULL)
	{
		double gl_version = strtod(version, NULL) + 0.01;
		int vermaj = (int)gl_version;
		int vermin = (int)(gl_version*10.0) % 10;

		while (glvers[glveridx][0] > vermaj || (glvers[glveridx][0] == vermaj &&
				glvers[glveridx][1] > vermin))
		{
			glveridx++;
			if (glvers[glveridx][0] == 0)
			{
				glveridx = 0;
				break;
			}
		}
	}

	WindowSamples = 0;
#ifdef ANDROID
	/*
	 * gl_multisample in the window surface itself under ANGLE: its samples live in tile memory and the frame's pass
	 * resolves them as each tile is written out, so a frame drawn straight into the window (FGLRenderer::
	 * WindowOutputWanted) keeps its MSAA in one render pass, no scene buffer resolved and drawn into the window. That pass
	 * has to be open at the swap: Swappy's EGL fence, which ended it before, is made after the swap for such a window (the
	 * app's SwappyController.cpp). The frames through the pipeline (effects, menus, wipes) use the scene's own samples as
	 * before, so do all frames after another count is chosen in the menu (the window keeps the samples it was made with
	 * until the next start). Up to 4: more costs tile memory on most GPUs. Not where ANGLE leaves the framebuffer fetch
	 * unused and the present's colour mapping needs it: every frame goes through the pipeline then. A window or a context
	 * that cannot be made with samples: the same version again without them.
	 */
	int windowSamples = (angle_enabled() && gl_multisample > 1 && gl_multisample <= 4) ? (int)gl_multisample : 0;
	if (windowSamples > 0 && angle_framebuffer_fetch_permanent() && (fabsf(vid_gamma - 2.2f) > 1e-4f || fabsf(vid_contrast - 1.f) > 1e-4f
		|| fabsf(vid_saturation - 1.f) > 1e-4f || vid_i_blackpoint > 1e-4f || fabsf(vid_i_whitepoint - 1.f) > 1e-4f))
	{
		windowSamples = 0;
	}
#endif
	for ( ; glvers[glveridx][0] > 0; ++glveridx)
	{
#ifdef ANDROID
		Priv::SetupPixelFormat(windowSamples, glvers[glveridx]);
		SDL_GL_SetAttribute(SDL_GL_MULTISAMPLEBUFFERS, windowSamples > 0 ? 1 : 0);	// (SetupPixelFormat sets them only for samples)
		SDL_GL_SetAttribute(SDL_GL_MULTISAMPLESAMPLES, windowSamples);
		Priv::CreateWindow(SDL_WINDOW_OPENGL | SDL_WINDOW_FULLSCREEN_DESKTOP );
#else
		Priv::SetupPixelFormat(0, glvers[glveridx]);
		Priv::CreateWindow(SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN | (fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0));
#endif
		if (Priv::window == nullptr)
		{
#ifdef ANDROID
			if (windowSamples > 0)
			{
				windowSamples = 0;	// this version again, without samples
				--glveridx;
			}
#endif
			continue;
		}

		// @Cockatrice - Create the aux contexts first with the expectation that they will be shared with the main context
		/*if(gl_max_transfer_threads > 0) {
			Printf("R_OPENGL: Creating additional contexts...\n");

			const int numAux = min((int)gl_max_transfer_threads, 4);
			int numCreated = 0;

			for (int x = 0; x < numAux; x++) {
				GLAuxContexts[x] = SDL_GL_CreateContext(Priv::window);

				
				if (GLAuxContexts[x] == NULL) {
					break;
				}
				
				numCreated++;
			}

			if (numCreated < numAux) {
				if (numCreated == 0) {
					Printf("R_OPENGL: Warning - Unable to create any additional context(s) [0/%d] (%s) \n\tTexture loading may be main-thread only.\n", numAux, SDL_GetError());
				} else {
					Printf("R_OPENGL: Warning - %d Contexts could not be created. Created %d of %d requested.\n\t(%s)\n", numAux - numCreated, numCreated, numAux, SDL_GetError());
				}
			}
			else {
				Printf("R_OPENGL: Created %d additional contexts\n", numCreated);
			}
		}*/

		GLContext = SDL_GL_CreateContext(Priv::window);
		if (GLContext == nullptr)
		{
			Priv::DestroyWindow();
#ifdef ANDROID
			if (windowSamples > 0)
			{
				windowSamples = 0;	// this version again, without samples
				--glveridx;
			}
#endif
		}
		else
		{
			GLStateTrack::Reset();	// (a new context: its defaults)
#ifdef ANDROID
			SDL_GL_MakeCurrent(Priv::window, GLContext);
			angle_blobcache_install("uzdoom_dev");
			if (windowSamples > 0)
			{
				int made = 0;
				if (SDL_GL_GetAttribute(SDL_GL_MULTISAMPLESAMPLES, &made) == 0 && made > 1) WindowSamples = windowSamples;
				Printf("MSAA: %d samples in the window (%d asked)\n", made, windowSamples);
			}
#endif
			break;
		}
	}
	if (Priv::window == nullptr)
	{
		I_FatalError("Could not create OpenGL window:\n%s\n",SDL_GetError());
	}
}

SystemGLFrameBuffer::~SystemGLFrameBuffer ()
{
	if (Priv::window)
	{
		if (GLContext)
		{
			SDL_GL_DeleteContext(GLContext);
		}

		for(int x = 0; x < int(sizeof(GLAuxContexts) / sizeof(GLAuxContexts[0])); x++) {
			if(GLAuxContexts[x]) SDL_GL_DeleteContext(GLAuxContexts[x]);
		}

		Priv::DestroyWindow();
	}
}

int SystemGLFrameBuffer::GetClientWidth()
{
	int width = 0;
	SDL_GL_GetDrawableSize(Priv::window, &width, nullptr);
	return width;
}

int SystemGLFrameBuffer::GetClientHeight()
{
	int height = 0;
	SDL_GL_GetDrawableSize(Priv::window, nullptr, &height);
	return height;
}

void SystemGLFrameBuffer::SetVSync( bool vsync )
{
#if defined (__APPLE__)
	const GLint value = vsync ? 1 : 0;
	CGLSetParameter( CGLGetCurrentContext(), kCGLCPSwapInterval, &value );
#else
	if (vsync)
	{
		if (SDL_GL_SetSwapInterval(-1) == -1)
			SDL_GL_SetSwapInterval(1);
	}
	else
	{
		SDL_GL_SetSwapInterval(0);
	}
#endif
}

#ifdef ANDROID
//==========================================================================
//
// The first frames after the context is created: what each frame leaves
// behind right before it is presented (bound frame buffer, viewport, color
// write mask, GL errors raised since the previous check, window and screen
// sizes) and whether the swap itself raised an EGL error. A frame that never
// reaches the screen is visible in these lines.
//
//==========================================================================

static int PresentDiagFrame = 0;
static const int PresentDiagFrames = 10;

static void LogStateBeforePresent(int frame, int windowW, int windowH, int screenW, int screenH)
{
	GLint fb = -1, viewport[4] = {};
	GLboolean mask[4] = {};
	glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fb);
	glGetIntegerv(GL_VIEWPORT, viewport);
	glGetBooleanv(GL_COLOR_WRITEMASK, mask);
	FString errors;
	for (int i = 0; i < 8; i++)
	{
		GLenum err = glGetError();
		if (err == GL_NO_ERROR) break;
		errors.AppendFormat(" 0x%04x", err);
	}
	Printf("present check %d: frame buffer %d, viewport %d,%d %dx%d, color mask %d%d%d%d, window %dx%d, screen %dx%d, GL errors:%s\n",
		frame, fb, viewport[0], viewport[1], viewport[2], viewport[3], mask[0], mask[1], mask[2], mask[3],
		windowW, windowH, screenW, screenH, errors.IsEmpty() ? " none" : errors.GetChars());
}

static void LogSwapResult(int frame, bool swappy)
{
	typedef int (*EGLGETERROR)(void);
	static EGLGETERROR eglGetErrorPtr = (EGLGETERROR)SDL_GL_GetProcAddress("eglGetError");
	const int err = eglGetErrorPtr ? eglGetErrorPtr() : 0x3000;
	Printf("present check %d: swapped through %s, EGL %s (0x%04x)\n", frame, swappy ? "Swappy" : "SDL",
		err == 0x3000 ? "ok" : "error", err);
}
#endif

void SystemGLFrameBuffer::SwapBuffers()
{
#ifdef ANDROID
	const bool diag = PresentDiagFrame < PresentDiagFrames;
	const int frame = ++PresentDiagFrame;
	if (diag) LogStateBeforePresent(frame, GetClientWidth(), GetClientHeight(), GetWidth(), GetHeight());
	if(SwappySwapBuffers()){
		if (diag) LogSwapResult(frame, true);
		return;
	}
	SDL_GL_SwapWindow(Priv::window);
	if (diag) LogSwapResult(frame, false);
#else
	SDL_GL_SwapWindow(Priv::window);
#endif
}


// @Cockatrice - This is messy but these are some accessors for basic context usage
// Aux and null contexts should only be used in texture load threads
void SystemGLFrameBuffer::setNULLContext() {
	SDL_GL_MakeCurrent(0, 0);
}

bool SystemGLFrameBuffer::setMainContext() {
	return SDL_GL_MakeCurrent(Priv::window, GLContext) == 0;
}

bool SystemGLFrameBuffer::setAuxContext(int index) {
	return SDL_GL_MakeCurrent(Priv::window, GLAuxContexts[index]) == 0;
}

int SystemGLFrameBuffer::numAuxContexts() {
	int num = 0;
	for (int x = 0; x < int(sizeof(GLAuxContexts) / sizeof(GLAuxContexts[0])); x++) if (GLAuxContexts[x] != NULL) num++;
	return num;
}

static const char* getGLErrorStr(GLenum err) {
	switch (err) {
		case GL_NO_ERROR:                      return "GL_NO_ERROR";
		case GL_INVALID_ENUM:                  return "GL_INVALID_ENUM";
		case GL_INVALID_VALUE:                 return "GL_INVALID_VALUE";
		case GL_INVALID_OPERATION:             return "GL_INVALID_OPERATION";
		case GL_OUT_OF_MEMORY:                 return "GL_OUT_OF_MEMORY";
#ifdef GL_STACK_UNDERFLOW
		case GL_STACK_UNDERFLOW:               return "GL_STACK_UNDERFLOW";
		case GL_STACK_OVERFLOW:                return "GL_STACK_OVERFLOW";
#endif
#ifdef GL_CONTEXT_LOST
		case GL_CONTEXT_LOST:				   return "GL_CONTEXT_LOST";
#endif
		default:                               return "Unknown OpenGL Error";
	}
}

int SystemGLFrameBuffer::createAuxContext() {
	// Find a free context
	int index = 0;

	for (; index < int(sizeof(GLAuxContexts) / sizeof(GLAuxContexts[0])); index++) {
		if (GLAuxContexts[index] == NULL)
			break;
	}

	if (index >= int(sizeof(GLAuxContexts) / sizeof(GLAuxContexts[0]))) {
		Printf(TEXTCOLOR_ORANGE"R_OPENGL: Warning - Ran out of space for more OpenGL contexts! (Current: %d)\n", numAuxContexts());
		return -1;
	}

	// Set main context so we can force sharing
	setMainContext();
	SDL_GL_SetAttribute(SDL_GL_SHARE_WITH_CURRENT_CONTEXT, 1);
	GLAuxContexts[index] = SDL_GL_CreateContext(Priv::window);
	setNULLContext();

				
	if (GLAuxContexts[index] == NULL) {
		GLenum err = glGetError();
		Printf(TEXTCOLOR_ORANGE"R_OPENGL: Warning - Unable to create additional context [%d] (%d : %s)\n", index, err, getGLErrorStr(err));
		return -1;
	}

	return index;
}


void ProcessSDLWindowEvent(const SDL_WindowEvent &event)
{
	switch (event.event)
	{
#ifndef ANDROID
	extern bool AppActive;

	case SDL_WINDOWEVENT_FOCUS_GAINED:
		S_SetSoundPaused(1);
		AppActive = true;
		break;

	case SDL_WINDOWEVENT_FOCUS_LOST:
		S_SetSoundPaused(0);
		AppActive = false;
		break;

	case SDL_WINDOWEVENT_MOVED:
		if (!vid_fullscreen)
		{
			int top = 0, left = 0;
			SDL_GetWindowBordersSize(Priv::window, &top, &left, nullptr, nullptr);
			win_x = event.data1-left;
			win_y = event.data2-top;
		}
		break;
#endif
	case SDL_WINDOWEVENT_RESIZED:
    case SDL_WINDOWEVENT_SIZE_CHANGED:
#ifndef ANDROID
		if (!vid_fullscreen && !Priv::fullscreenSwitch)
		{
			win_w = event.data1;
			win_h = event.data2;
		}
#else
		int w,h;
        SDL_GL_GetDrawableSize(Priv::window, &w, &h);
        win_w = w;
        win_h = h;
#endif
		break;

	case SDL_WINDOWEVENT_MAXIMIZED:
		win_maximized = true;
		break;

	case SDL_WINDOWEVENT_RESTORED:
		win_maximized = false;
		break;
	}
}


// each platform has its own specific version of this function.
void I_SetWindowTitle(const char* caption)
{
	if (caption)
	{
		SDL_SetWindowTitle(Priv::window, caption);
	}
	else
	{
		FString default_caption;
		default_caption.Format(GAMENAME " %s (%s)", GetVersionString(), GetGitTime());
		SDL_SetWindowTitle(Priv::window, default_caption.GetChars());
	}
}


void I_FocusWindow()
{
	SDL_RaiseWindow(Priv::window);
}

#ifdef ANDROID
extern "C" {
__attribute__((used)) __attribute__((visibility("default")))
void UpdateHarmGLESVersion(int targetHarmGLESVersion) {
    // 4 selected the removed GLES 3.2 path; the GLES renderer now targets GLES 3.0.
    harm_gl_es = targetHarmGLESVersion == 4 ? HARM_GL_ES_GLES3 : targetHarmGLESVersion;
}

__attribute__((used)) __attribute__((visibility("default")))
void UpdateUseOpenGLESState(int useOpenGLES) {
    g_useOpenGLES = useOpenGLES != 0;
}
}

#endif
