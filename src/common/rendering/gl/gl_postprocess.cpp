/*
** gl_postprocess.cpp
**
** Postprocessing framework
**
**---------------------------------------------------------------------------
**
** Copyright 2017-2025 GZDoom Maintainers and Contributors
** Copyright 2025-2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
** Copyright 2016-2020 Magnus Norddahl
**
** SPDX-License-Identifier: Zlib
**
**---------------------------------------------------------------------------
**
*/

#include "gl_system.h"
#include "m_png.h"
#include "gl_buffers.h"
#include "gl_framebuffer.h"
#include "gl_debug.h"
#include "gl_renderbuffers.h"
#include "gl_renderer.h"
#include "gl_postprocessstate.h"
#include "gl_shaderprogram.h"
#include "hwrenderer/postprocessing/hw_postprocess.h"
#include "hwrenderer/postprocessing/hw_postprocess_cvars.h"
#include "flatvertices.h"
#include "r_videoscale.h"
#include "v_video.h"

#include "hw_vrmodes.h"
#include "v_draw.h"

#include "i_time.h"
#include "g_levellocals.h"
#include "menustate.h"
#include "d_event.h"
#include "gamestate.h"
#include "c_console.h"
#include "palutil.h"

extern bool vid_hdr_active;

CVAR(Int, gl_dither_bpc, 0, CVAR_ARCHIVE | CVAR_GLOBALCONFIG | CVAR_NOINITCALL)

// A frame that needs nothing of the pipeline (no MSAA, no effect, no SSAO, no menu, no scaling, a wipe neither
// starting nor near) draws straight into the window: no image stored and drawn into the window again
CVAR(Bool, gl_windowframes, true, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)

namespace OpenGLRenderer
{


//-----------------------------------------------------------------------------
//
// Window frames (GLES)
//
// The present (DrawPresentTexture) maps the image through vid_gamma, vid_contrast, vid_saturation, the black and
// white points and the dither: with the defaults (gamma 2.2, the rest neutral, no dither) it gives the image back as
// it is. A frame without anything that reads the pipeline is then drawn straight into the window, and the pipeline's
// own pass and the present (a read and a write of the whole screen) are gone. The special colormap and the tonemap
// (PPRenderState::MapInPlace) and settings off their defaults are applied by draws at the end of the window's pass
// reading each pixel where it is (EXT_shader_framebuffer_fetch); without the extension every frame keeps the
// pipeline.
//
// A frame whose effects read the pipeline (a mod's post process shaders, FXAA, the tonemap) keeps it up to the last
// pass of its post process, which writes the window instead (the window tail: PPRenderState::FinalOutputToWindow);
// the 2D follows in the window, the colour mapping in place as above, and the present is gone as well. With nothing but
// the bloom, a multisampled scene or the ambient occlusion that pass is theirs (Postprocess::EndsWithPass1,
// EndsWithSSAO), and the rest of the scene follows in the window too. The menu's blur ends there the same way.
//
//-----------------------------------------------------------------------------

static float PresentColorScale()
{
	return (gl_dither_bpc == -1) ? 255.0f : (float)((1 << gl_dither_bpc) - 1);
}

static bool PresentNeutral()
{
	return fabsf(clamp<float>(vid_gamma, 0.1f, 4.f) - 2.2f) < 1e-4f && fabsf(clamp<float>(vid_contrast, 0.1f, 3.f) - 1.f) < 1e-4f
		&& fabsf(clamp<float>(vid_saturation, -15.0f, 15.f) - 1.f) < 1e-4f && clamp<float>(vid_i_blackpoint, 0.f, 1.f) < 1e-4f
		&& fabsf(clamp<float>(vid_i_whitepoint, 0.f, 5.f) - 1.f) < 1e-4f && PresentColorScale() == 0.0f;
}

int FGLRenderer::WindowOutputWanted()
{
	bool window = gl_windowframes && gl.esversion > 0 && mBuffers == mScreenBuffers && VRMode::GetVRMode(true)->mEyeCount == 1
		&& !vid_hdr_active;
	if (mForceFrameTarget)
	{
		// the frame a wipe starts in: WipeEndScreen reads the pipeline
		mForceFrameTarget = false;
		window = false;
	}
	// the menus: their blur reads the pipeline, and may write the window
	const bool menu = menuactive != MENU_Off;
	window = window && (!menu || gl_tilepost);
	if (window)
	{
		// the image is the window's, pixel for pixel: no scaling, no letterbox
		const int clientWidth = framebuffer->GetClientWidth();
		const int clientHeight = framebuffer->GetClientHeight();
		const IntRect &box = screen->mOutputLetterbox;
		const IntRect &viewport = screen->mScreenViewport;
		window = box.left == 0 && box.top == 0 && box.width == clientWidth && box.height == clientHeight
			&& viewport.width == clientWidth && viewport.height == clientHeight
			&& mScreenBuffers->GetWidth() == clientWidth && mScreenBuffers->GetHeight() == clientHeight;
	}
	// the present's colour mapping, after the 2D: nothing to do at the defaults or with the hardware's gamma ramp,
	// else a draw reading each pixel in place
	window = window && (PresentNeutral() || framebuffer->IsHWGammaActive() || (gl.framebufferFetch != 0 && !mFetchFailed));
	// The wipe's start screen is the pipeline's last image: a frame through it every half second at 60 fps, and when
	// the game is about to change its state (a wipe follows that)
	// Only the level's own frames go to the window, no menu, no console over them: a text screen, an intermission, the
	// title map and the demos, a menu (new game, load) and the console (map) change the game's state in the same tic as
	// the key or the timer (ga_worlddone, ga_newgame: no frame in between sees the action), and the wipe that follows
	// started from the pipeline's last image, black or seconds old. Every frame of those goes through the pipeline.
	window = window && gamestate == GS_LEVEL && !menu && ConsoleState == c_up;
	if (window && (gameaction != ga_nothing || ++mFramesSinceTarget >= 30))
		window = false;
	if (!window)
	{
		mFramesSinceTarget = 0;
		return 0;
	}
	if (menu)
		return 3;
	// the whole frame: the window's own samples, as many as the scene's (gl_multisample at the start: the window keeps
	// them, another count from the menu goes through the pipeline at its own until the next start), no effect but color
	// maps drawn in place, no SSAO. The frames through the pipeline (effects, the menu, a wipe's start) keep the scene's
	// samples.
	const int sceneSamples = mScreenBuffers->GetSceneSamples();
	if (GLPPRenderState::MapsAvailable() && max(sceneSamples, 1) == max(gl.windowSamples, 1) && !hw_postprocess.NeedsSceneTexture(gl_tilepost, true))
		return 2;
	return 1;
}

// the window frames' program: the present's colour mapping (shaders/pp/present.fp), reading the pixel where it draws it
static bool BuildFetchProgram(unsigned int &program, int uniforms[8])
{
	static const char *const vertexSource =
		"#version 300 es\nin vec4 PositionInProjection;\nvoid main() { gl_Position = PositionInProjection; }\n";
	static const char *const body =
		"uniform float InvGamma;\nuniform float Contrast;\nuniform float Saturation;\nuniform float BlackPoint;\n"
		"uniform float WhitePoint;\nuniform float ColorScale;\nuniform int GrayFormula;\nuniform sampler2D DitherTexture;\n"
		"vec4 ApplyGamma(vec4 c)\n{\n"
		"	c.rgb = clamp(c.rgb, vec3(0.0), vec3(2.0));\n"
		"	vec3 val = pow(c.rgb, vec3(2.2));\n"
		"	vec3 weights = (GrayFormula == 2) ? vec3(0.2126, 0.7152, 0.0722) : (GrayFormula == 1) ? vec3(0.3, 0.56, 0.14) : vec3(1.0 / 3.0);\n"
		"	float lum = dot(val, weights);\n"
		"	val = mix(vec3(lum), val, Saturation);\n"
		"	val = val * Contrast - (Contrast - 1.0) * 0.5;\n"
		"	val = val * (WhitePoint - BlackPoint) + BlackPoint;\n"
		"	val = pow(max(val, vec3(0.0)), vec3(InvGamma));\n"
		"	return vec4(val, 1.0);\n}\n"
		"vec4 Dither(vec4 c)\n{\n"
		"	if (ColorScale == 0.0) return c;\n"
		"	vec2 texSize = vec2(textureSize(DitherTexture, 0));\n"
		"	float threshold = texture(DitherTexture, gl_FragCoord.xy / texSize).r;\n"
		"	return vec4(floor(c.rgb * ColorScale + threshold) / ColorScale, c.a);\n}\n"
		"void main() { FragColor = Dither(ApplyGamma(FragColor)); }\n";
	FString fragmentSource = gl.framebufferFetch == 1
		? "#version 300 es\n#extension GL_EXT_shader_framebuffer_fetch : require\nprecision highp float;\n"
		  "layout(location = 0) inout vec4 FragColor;\n"
		: "#version 300 es\n#extension GL_EXT_shader_framebuffer_fetch_non_coherent : require\nprecision highp float;\n"
		  "layout(location = 0, noncoherent) inout vec4 FragColor;\n";
	fragmentSource << body;
	const char *sources[2] = { vertexSource, fragmentSource.GetChars() };
	const GLenum types[2] = { GL_VERTEX_SHADER, GL_FRAGMENT_SHADER };
	GLuint built = glCreateProgram();
	bool ok = built != 0;
	for (int i = 0; i < 2 && ok; i++)
	{
		GLuint shader = glCreateShader(types[i]);
		glShaderSource(shader, 1, &sources[i], nullptr);
		glCompileShader(shader);
		GLint status = 0;
		glGetShaderiv(shader, GL_COMPILE_STATUS, &status);
		if (status) glAttachShader(built, shader);
		else ok = false;
		glDeleteShader(shader);
	}
	if (ok)
	{
		glBindAttribLocation(built, VATTR_VERTEX, "PositionInProjection");
		glLinkProgram(built);
		GLint status = 0;
		glGetProgramiv(built, GL_LINK_STATUS, &status);
		ok = status != 0;
	}
	if (!ok)
	{
		Printf("GL: the window frames' colour mapping program did not build\n");
		if (built != 0) glDeleteProgram(built);
		return false;
	}
	program = built;
	static const char *const names[8] = { "InvGamma", "Contrast", "Saturation", "BlackPoint", "WhitePoint", "ColorScale", "GrayFormula", "DitherTexture" };
	for (int i = 0; i < 8; i++)
		uniforms[i] = glGetUniformLocation(built, names[i]);
	return true;
}

bool FGLRenderer::ColorMapWindowInPlace()
{
	if (PresentNeutral() || framebuffer->IsHWGammaActive())
		return false;
	if (mFetchProgram == 0 && !mFetchFailed)
		mFetchFailed = !BuildFetchProgram(mFetchProgram, mFetchUniforms);
	if (mFetchFailed)
		return false;
	FGLPostProcessState savedState;
	savedState.SaveTextureBindings(2);
	mBuffers->BindCurrentFB();	// the window
	glViewport(0, 0, framebuffer->GetClientWidth(), framebuffer->GetClientHeight());
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	mBuffers->BindDitherTexture(1);
	glActiveTexture(GL_TEXTURE0);
	glUseProgram(mFetchProgram);
	glUniform1f(mFetchUniforms[0], 1.0f / clamp<float>(vid_gamma, 0.1f, 4.f));
	glUniform1f(mFetchUniforms[1], clamp<float>(vid_contrast, 0.1f, 3.f));
	glUniform1f(mFetchUniforms[2], clamp<float>(vid_saturation, -15.0f, 15.f));
	glUniform1f(mFetchUniforms[3], clamp<float>(vid_i_blackpoint, 0.f, 1.f));
	glUniform1f(mFetchUniforms[4], clamp<float>(vid_i_whitepoint, 0.f, 5.f));
	glUniform1f(mFetchUniforms[5], PresentColorScale());
	glUniform1i(mFetchUniforms[6], static_cast<int>(gl_satformula));
	glUniform1i(mFetchUniforms[7], 1);
	if (gl.framebufferFetch == 2)
	{
		// (a non-coherent fetch waits for what the frame drew first)
		typedef void (APIENTRY *FETCHBARRIER)(void);
		((FETCHBARRIER)gl.pFramebufferFetchBarrier)();
	}
	RenderScreenQuad();
	return true;
}

void FGLRenderer::RenderScreenQuad()
{
	auto buffer = static_cast<GLVertexBuffer *>(screen->mVertexData->GetBufferObjects().first);
	buffer->Bind(nullptr);
	glDrawArrays(GL_TRIANGLE_STRIP, FFlatVertexBuffer::PRESENT_INDEX, 3);
}

void FGLRenderer::PostProcessScene(int fixedcm, float flash, const std::function<void()> &afterBloomDrawEndScene2D)
{
	if (mBuffers->WindowFrame())
	{
		// a window frame has no pass to run: the weapon and the end scene 2D into the window, then the tonemap and the
		// colormap as Pass2 would have drawn them
		mBuffers->BindCurrentFB();
		if (afterBloomDrawEndScene2D) afterBloomDrawEndScene2D();
		GLPPRenderState renderstate(mBuffers);
		renderstate.InPlaceMaps = GLPPRenderState::MapsAvailable();
		if (renderstate.InPlaceMaps) hw_postprocess.tonemap.Render(&renderstate);
		if (renderstate.InPlaceMaps) hw_postprocess.colormap.Render(&renderstate, fixedcm, flash);
		return;
	}
	int sceneWidth = mBuffers->GetSceneWidth();
	int sceneHeight = mBuffers->GetSceneHeight();

	GLPPRenderState renderstate(mBuffers);

	renderstate.TimeDelta = static_cast<float>(GetDeltaTime());
	renderstate.Time = static_cast<float>(screen->FrameTime / 1000.0);
	renderstate.TimeGame = static_cast<float>(primaryLevel->LocalWorldTimer / (double)GameTicRate);

	const bool windowTail = mWindowTailWanted && mBuffers == mScreenBuffers;
	{
		FGLPostProcessState savedState;	// (one for all the passes)
		// the window tail, with nothing but maps drawn in place after the first passes: the last of those writes it
		renderstate.FinalOutputToWindow = windowTail && hw_postprocess.EndsWithPass1(&renderstate, fixedcm, flash);
		hw_postprocess.Pass1(&renderstate, fixedcm, sceneWidth, sceneHeight);
	}
	mBuffers->BindCurrentFB();
	if (afterBloomDrawEndScene2D) afterBloomDrawEndScene2D();
	FGLPostProcessState savedState;
	// the window tail: the last pass of Pass2 writes the window, unless the screen stage's shaders come after the
	// 2D (their last one takes it then, CopyToBackbuffer) or a shader reads the last input (it holds Pass2's result)
	renderstate.FinalOutputToWindow = windowTail && !mBuffers->WindowFrame()
		&& !hw_postprocess.customShaders.AnyEnabled("screen") && !hw_postprocess.customShaders.AnyEnabledUsesLastInput();
	hw_postprocess.Pass2(&renderstate, fixedcm, flash, sceneWidth, sceneHeight);
}

//-----------------------------------------------------------------------------
//
// Adds ambient occlusion to the scene
//
//-----------------------------------------------------------------------------

// gbufferDone: no portal after it draws into the G-buffer again
void FGLRenderer::AmbientOccludeScene(float m5, bool gbufferDone)
{
	int sceneWidth = mBuffers->GetSceneWidth();
	int sceneHeight = mBuffers->GetSceneHeight();

	FGLPostProcessState savedState;
	GLPPRenderState renderstate(mBuffers);
	renderstate.KeepSceneDepth = true;	// the scene goes on
	// nothing reads the scene once it is finished: the occluded scene and its depth into the window, the rest of it there
	renderstate.FinalOutputToWindow = gbufferDone && mWindowTailWanted && mBuffers == mScreenBuffers && mBuffers->GetSceneSamples() <= 1
		&& hw_postprocess.EndsWithSSAO(&renderstate);
	// else on a tiler into the scene's second set of targets, where the scene goes on
	renderstate.RestartScene = !renderstate.FinalOutputToWindow && renderstate.TilePasses && mBuffers->CanRestartScene(screen->stencilValue, !gbufferDone);
	renderstate.RestartSceneData = !gbufferDone;
	// GLES: multisampled G-buffer attachments are resolved into textures first (the whole of them: the scissor test is
	// off now), with the stencil of a portal's scene for its restart
	mBuffers->ResolveSceneData(renderstate.RestartScene && screen->stencilValue > 0);
	hw_postprocess.ssao.Render(&renderstate, m5, sceneWidth, sceneHeight);
}

void FGLRenderer::BlurScene(float gameinfobluramount, bool force)
{
	int sceneWidth = mBuffers->GetSceneWidth();
	int sceneHeight = mBuffers->GetSceneHeight();

	FGLPostProcessState savedState;
	GLPPRenderState renderstate(mBuffers);
	renderstate.FinalOutputToWindow = mWindowBlurWanted && mBuffers == mScreenBuffers && !mBuffers->WindowFrame();

	auto vrmode = VRMode::GetVRMode(true);
	int eyeCount = vrmode->mEyeCount;
	for (int i = 0; i < eyeCount; ++i)
	{
		hw_postprocess.bloom.RenderBlur(&renderstate, sceneWidth, sceneHeight, gameinfobluramount, force);
		if (eyeCount - i > 1) mBuffers->NextEye(eyeCount);
	}
}

void FGLRenderer::ClearTonemapPalette()
{
	hw_postprocess.tonemap.ClearTonemapPalette();
}

//-----------------------------------------------------------------------------
//
// Copies the rendered screen to its final destination
//
//-----------------------------------------------------------------------------

void FGLRenderer::Flush()
{
	auto vrmode = VRMode::GetVRMode(true);
	if (vrmode->mEyeCount == 1)
	{
		CopyToBackbuffer(nullptr, true);
	}
	else
	{
		// Render 2D to eye textures
		int eyeCount = vrmode->mEyeCount;
		for (int eye_ix = 0; eye_ix < eyeCount; ++eye_ix)
		{
			screen->Draw2D();
			if (eyeCount - eye_ix > 1)
				mBuffers->NextEye(eyeCount);
		}
		twod->Clear();

		FGLPostProcessState savedState;
		FGLDebug::PushGroup("PresentEyes");
		// Note: This here is the ONLY place in the entire engine where the OpenGL dependent parts of the Stereo3D code need to be dealt with.
		// There's absolutely no need to create a overly complex class hierarchy for just this.
		PresentStereo();
		FGLDebug::PopGroup();
	}
}

//-----------------------------------------------------------------------------
//
// A wipe's end screen: the frame's 2D and the screen stage of the mods' shaders into the pipeline, what Flush has
// before its copy to the window. Not the copy: the wipe's first frame covers the window before any swap (on the
// phone the frame a wipe started in presented twice, the second loading the window's depth/stencil). A window
// frame (none: WipeStartScreen forced the frame target) and stereo flush.
//
//-----------------------------------------------------------------------------

void FGLRenderer::FinishFrameInPipeline()
{
	if (VRMode::GetVRMode(true)->mEyeCount != 1 || mBuffers->WindowFrame())
	{
		Flush();
		return;
	}
	mWindowTailWanted = false;
	screen->Draw2D();
	twod->Clear();
	GLPPRenderState renderstate(mBuffers);
	renderstate.FinalOutputToWindow = false;
	hw_postprocess.customShaders.Run(&renderstate, "screen");
	mBuffers->InvalidateBoundDepth();
}

//-----------------------------------------------------------------------------
//
// Gamma correct while copying to frame buffer
//
//-----------------------------------------------------------------------------

void FGLRenderer::CopyToBackbuffer(const IntRect *bounds, bool applyGamma)
{
	const bool windowTail = mWindowTailWanted && mBuffers == mScreenBuffers;
	mWindowTailWanted = false;	// (a copy outside the frame, the startup screen's, keeps the pipeline)
	if (!bounds && mBuffers->WindowFrame())
	{
		// a window frame, or the post process ended in the window: the 2D into the window, the mapping in place,
		// nothing to copy
		screen->Draw2D();
		twod->Clear();
		if (applyGamma) ColorMapWindowInPlace();
		// a frame drawn before the next BeginFrame (a wipe's, the startup screen's) clears the window again
		mBuffers->SetWindowFrame(true);
		return;
	}
	screen->Draw2D();	// draw all pending 2D stuff before copying the buffer
	twod->Clear();

	GLPPRenderState renderstate(mBuffers);
	// the window tail of the screen stage: its last shader writes the window, after the 2D
	renderstate.FinalOutputToWindow = !bounds && windowTail && !hw_postprocess.customShaders.AnyEnabledUsesLastInput();
	hw_postprocess.customShaders.Run(&renderstate, "screen");
	if (!bounds && mBuffers->WindowFrame())
	{
		if (applyGamma) ColorMapWindowInPlace();
		mBuffers->SetWindowFrame(true);
		return;
	}

	FGLDebug::PushGroup("CopyToBackbuffer");
	FGLPostProcessState savedState;
	savedState.SaveTextureBindings(2);
	// The 2D was the last thing drawn into the scene/pipeline frame buffer: drop its depth/stencil
	// while it is still bound, before a tiler writes them out on the switch to the window.
	if (!bounds) mBuffers->InvalidateBoundDepth();
	mBuffers->BindOutputFB();

	IntRect box;
	if (bounds)
	{
		box = *bounds;
	}
	else
	{
#ifdef ANDROID
		// A full clear tells a tile-based GPU that nothing of the previous frame is needed
		// (no tile loads); the present pass then covers the letterbox.
		glDisable(GL_SCISSOR_TEST);
		glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT);
#else
		ClearBorders();
#endif
		box = screen->mOutputLetterbox;
	}

	mBuffers->BindCurrentTexture(0);
	DrawPresentTexture(box, applyGamma);
	// The pipeline depth buffer is not read after the frame's 2D/HUD drawing.
	if (!bounds) mBuffers->InvalidatePipelineDepth();
	FGLDebug::PopGroup();
}

void FGLRenderer::DrawPresentTexture(const IntRect &box, bool applyGamma)
{
	glViewport(box.left, box.top, box.width, box.height);

	mBuffers->BindDitherTexture(1);

	glActiveTexture(GL_TEXTURE0);
	PPGLTexture::SetBoundFilter(0, ViewportLinearScale() ? GL_LINEAR : GL_NEAREST);	// (the texture its caller bound at unit 0)

	mPresentShader->Bind();
	if (!applyGamma || framebuffer->IsHWGammaActive())
	{
		mPresentShader->Uniforms->InvGamma = 1.0f;
		mPresentShader->Uniforms->Contrast = 1.0f;
		mPresentShader->Uniforms->Saturation = 1.0f;
		mPresentShader->Uniforms->BlackPoint = 0.0f;
		mPresentShader->Uniforms->WhitePoint = 1.0f;
	}
	else
	{
		mPresentShader->Uniforms->InvGamma = 1.0f / clamp<float>(vid_gamma, 0.1f, 4.f);
		mPresentShader->Uniforms->Contrast = clamp<float>(vid_contrast, 0.1f, 3.f);
		mPresentShader->Uniforms->Saturation = clamp<float>(vid_saturation, -15.0f, 15.f);
		mPresentShader->Uniforms->BlackPoint = clamp<float>(vid_i_blackpoint, 0.f, 1.f);
		mPresentShader->Uniforms->WhitePoint = clamp<float>(vid_i_whitepoint, 0.f, 5.f);
		mPresentShader->Uniforms->GrayFormula = static_cast<int>(gl_satformula);
	}
	if (vid_hdr_active && framebuffer->IsFullscreen())
	{
		// Full screen exclusive mode treats a rgba16f frame buffer as linear.
		// It probably will eventually in desktop mode too, but the DWM doesn't seem to support that.
		mPresentShader->Uniforms->HdrMode = 1;
		mPresentShader->Uniforms->ColorScale = (gl_dither_bpc == -1) ? 1023.0f : (float)((1 << gl_dither_bpc) - 1);
	}
	else
	{
		mPresentShader->Uniforms->HdrMode = 0;
		mPresentShader->Uniforms->ColorScale = (gl_dither_bpc == -1) ? 255.0f : (float)((1 << gl_dither_bpc) - 1);
	}
	mPresentShader->Uniforms->Scale = { screen->mScreenViewport.width / (float)mBuffers->GetWidth(), screen->mScreenViewport.height / (float)mBuffers->GetHeight() };
	mPresentShader->Uniforms->Offset = { 0.0f, 0.0f };
	mPresentShader->Uniforms.SetData();
	static_cast<GLDataBuffer*>(mPresentShader->Uniforms.GetBuffer())->BindBase();
	RenderScreenQuad();
}

//-----------------------------------------------------------------------------
//
// Fills the black bars around the screen letterbox
//
//-----------------------------------------------------------------------------

void FGLRenderer::ClearBorders()
{
	const auto &box = screen->mOutputLetterbox;

	int clientWidth = framebuffer->GetClientWidth();
	int clientHeight = framebuffer->GetClientHeight();
	if (clientWidth == 0 || clientHeight == 0)
		return;

	glViewport(0, 0, clientWidth, clientHeight);
	glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
	glEnable(GL_SCISSOR_TEST);
	if (box.top > 0)
	{
		glScissor(0, 0, clientWidth, box.top);
		glClear(GL_COLOR_BUFFER_BIT);
	}
	if (clientHeight - box.top - box.height > 0)
	{
		glScissor(0, box.top + box.height, clientWidth, clientHeight - box.top - box.height);
		glClear(GL_COLOR_BUFFER_BIT);
	}
	if (box.left > 0)
	{
		glScissor(0, box.top, box.left, box.height);
		glClear(GL_COLOR_BUFFER_BIT);
	}
	if (clientWidth - box.left - box.width > 0)
	{
		glScissor(box.left + box.width, box.top, clientWidth - box.left - box.width, box.height);
		glClear(GL_COLOR_BUFFER_BIT);
	}
	glDisable(GL_SCISSOR_TEST);
}

}
