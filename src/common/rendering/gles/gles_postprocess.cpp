/*
** gles_postprocess.cpp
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

#include "gles_system.h"
#include "m_png.h"
#include "gles_buffers.h"
#include "gles_framebuffer.h"
#include "gles_renderbuffers.h"
#include "gles_renderer.h"
#include "gles_postprocessstate.h"
#include "gles_shaderprogram.h"
#include "hwrenderer/postprocessing/hw_postprocess.h"
#include "hwrenderer/postprocessing/hw_postprocess_cvars.h"
#include "flatvertices.h"
#include "r_videoscale.h"
#include "v_video.h"

#include "hw_vrmodes.h"
#include "v_draw.h"
#include "gles_renderstate.h"
#include "menustate.h"
#include "d_event.h"
#include "gamestate.h"
#include "c_console.h"

#include "i_time.h"
#include "g_levellocals.h"

extern bool vid_hdr_active;

// The GL renderer's post-process effects on the OpenGL ES 3.0 path: bloom, exposure, tonemap,
// lens distortion, FXAA, menu blur and the mods' custom post-process shaders (GLDEFS
// HardwareShader PostProcess). Off: the scene goes to the screen as it is.
CVAR(Bool, gles_postprocess, true, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)

// A frame that needs nothing of the scene texture (no MSAA, no effect, no menu, no scaling, a wipe neither starting
// nor near) draws straight into the window: no image stored and drawn into the window again (FGLRenderer::BeginFrame)
CVAR(Bool, gles_windowframes, true, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)

namespace OpenGLESRenderer
{

int gl_dither_bpc = -1;

bool UsePostProcess()
{
	return gles.glesMode == GLES_MODE_GLES3 && gles_postprocess;
}

//-----------------------------------------------------------------------------
//
// Window frames
//
// The present (DrawPresentTexture) maps the image through vid_gamma, vid_contrast, vid_saturation and the black and
// white points: with the defaults (gamma 2.2, the rest neutral) it gives the image back as it is. A frame without
// anything that reads the scene texture is then drawn straight into the window, and the scene texture's own pass and
// the present (a read and a write of the whole screen) are gone. The tonemap (PPRenderState::MapInPlace) and settings
// off their defaults are applied by draws at the end of the window's pass reading each pixel where it is
// (EXT_shader_framebuffer_fetch); without the extension such frames keep the scene texture.
//
// A frame whose effects read the scene texture (a mod's post process shaders, FXAA, the tonemap) keeps it up to the
// last pass of its post process, which writes the window instead (the window tail: PPRenderState::
// FinalOutputToWindow); the 2D follows in the window, the colour mapping in place as above, and the present is gone
// as well. With nothing but the bloom or a multisampled scene that pass is theirs (Postprocess::EndsWithPass1), and the
// weapon follows in the window too. The menu's blur ends there the same way.
//
//-----------------------------------------------------------------------------

static bool PresentNeutral()
{
	return fabsf(clamp<float>(vid_gamma, 0.1f, 4.f) - 2.2f) < 1e-4f && fabsf(clamp<float>(vid_contrast, 0.1f, 3.f) - 1.f) < 1e-4f
		&& fabsf(clamp<float>(vid_saturation, -15.0f, 15.f) - 1.f) < 1e-4f && clamp<float>(vid_i_blackpoint, 0.f, 1.f) < 1e-4f
		&& fabsf(clamp<float>(vid_i_whitepoint, 0.f, 5.f) - 1.f) < 1e-4f;
}

static bool FetchColorMapAvailable()
{
	return gles.framebufferFetch == 1 || (gles.framebufferFetch == 2 && gles.glesMode == GLES_MODE_GLES3);
}

int FGLRenderer::WindowOutputWanted()
{
	bool window = gles_windowframes && mBuffers == mScreenBuffers;
	if (mForceFrameTarget)
	{
		// the frame a wipe starts in: WipeEndScreen reads the scene texture
		mForceFrameTarget = false;
		window = false;
	}
	// the menus: their blur reads the scene texture, and may write the window
	const bool menu = menuactive != MENU_Off;
	window = window && (!menu || (UsePostProcess() && gl_tilepost));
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
	window = window && (PresentNeutral() || framebuffer->IsHWGammaActive() || (FetchColorMapAvailable() && !mFetchPresentFailed));
	// The wipe's start screen is the scene texture's last image: a frame through it every half second at 60 fps, and
	// when the game is about to change its state (a wipe follows that)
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
	// them, another count from the menu goes through the scene texture at its own until the next start), no effect but
	// a tonemap drawn in place (this renderer has no SSAO). The frames through the scene texture keep its samples.
	const int sceneSamples = mScreenBuffers->GetSceneSamples();
	if (max(sceneSamples, 1) == max(gles.windowSamples, 1) && !(UsePostProcess() && hw_postprocess.NeedsSceneTexture(gl_tilepost && GLPPRenderState::MapsAvailable(), false)))
		return 2;
	return 1;
}

bool FGLRenderer::ColorMapWindowInPlace()
{
	if (PresentNeutral() || !FetchColorMapAvailable() || mFetchPresentFailed)
		return false;
	if (mFetchPresentProgram == 0)
	{
		const bool es3 = gles.glesMode == GLES_MODE_GLES3;
		const char *vertexSource = es3
			? "#version 300 es\nin vec4 PositionInProjection;\nvoid main() { gl_Position = PositionInProjection; }\n"
			: "attribute vec4 PositionInProjection;\nvoid main() { gl_Position = PositionInProjection; }\n";
		// the present's mapping (shaders_gles/pp/present.fp), the pixel read where it is drawn
		static const char *const mapping =
			"precision mediump float;\n"
			"uniform float InvGamma;\nuniform float Contrast;\nuniform float Saturation;\nuniform float BlackPoint;\nuniform float WhitePoint;\n"
			"vec4 ApplyGamma(vec4 c)\n{\n"
			"	vec3 valgray = vec3(dot(c.rgb, vec3(0.3, 0.56, 0.14)));\n"
			"	valgray = mix(valgray, c.rgb, Saturation);\n"
			"	valgray = pow(valgray, vec3(2.2));\n"
			"	vec3 val = valgray * Contrast - (Contrast - 1.0) * 0.5;\n"
			"	val = val * (WhitePoint - BlackPoint) + BlackPoint;\n"
			"	val = pow(max(val, vec3(0.0)), vec3(InvGamma));\n"
			"	return vec4(val, 1.0);\n}\n";
		FString fragmentSource;
		if (!es3)
			fragmentSource << "#extension GL_EXT_shader_framebuffer_fetch : require\n" << mapping
				<< "void main() { gl_FragColor = ApplyGamma(gl_LastFragData[0]); }\n";
		else if (gles.framebufferFetch == 1)
			fragmentSource << "#version 300 es\n#extension GL_EXT_shader_framebuffer_fetch : require\n" << mapping
				<< "layout(location = 0) inout vec4 FragColor;\nvoid main() { FragColor = ApplyGamma(FragColor); }\n";
		else
			fragmentSource << "#version 300 es\n#extension GL_EXT_shader_framebuffer_fetch_non_coherent : require\n" << mapping
				<< "layout(location = 0, noncoherent) inout vec4 FragColor;\nvoid main() { FragColor = ApplyGamma(FragColor); }\n";
		const char *sources[2] = { vertexSource, fragmentSource.GetChars() };
		const GLenum types[2] = { GL_VERTEX_SHADER, GL_FRAGMENT_SHADER };
		GLuint program = glCreateProgram();
		bool ok = program != 0;
		for (int i = 0; i < 2 && ok; i++)
		{
			GLuint shader = glCreateShader(types[i]);
			glShaderSource(shader, 1, &sources[i], nullptr);
			glCompileShader(shader);
			GLint status = 0;
			glGetShaderiv(shader, GL_COMPILE_STATUS, &status);
			if (status) glAttachShader(program, shader);
			else ok = false;
			glDeleteShader(shader);
		}
		if (ok)
		{
			glBindAttribLocation(program, VATTR_VERTEX, "PositionInProjection");
			glLinkProgram(program);
			GLint status = 0;
			glGetProgramiv(program, GL_LINK_STATUS, &status);
			ok = status != 0;
		}
		if (!ok)
		{
			// the frames that would need it keep the scene texture from now on
			Printf("GLES: the window frames' colour mapping did not build\n");
			if (program != 0) glDeleteProgram(program);
			mFetchPresentFailed = true;
			return false;
		}
		mFetchPresentProgram = program;
		static const char *const names[5] = { "InvGamma", "Contrast", "Saturation", "BlackPoint", "WhitePoint" };
		for (int i = 0; i < 5; i++)
			mFetchPresentUniforms[i] = glGetUniformLocation(program, names[i]);
	}

	FGLPostProcessState savedState;
	mBuffers->BindCurrentFB();	// the window
	glViewport(0, 0, framebuffer->GetClientWidth(), framebuffer->GetClientHeight());
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	glUseProgram(mFetchPresentProgram);
	glUniform1f(mFetchPresentUniforms[0], 1.0f / clamp<float>(vid_gamma, 0.1f, 4.f));
	glUniform1f(mFetchPresentUniforms[1], clamp<float>(vid_contrast, 0.1f, 3.f));
	glUniform1f(mFetchPresentUniforms[2], clamp<float>(vid_saturation, -15.0f, 15.f));
	glUniform1f(mFetchPresentUniforms[3], clamp<float>(vid_i_blackpoint, 0.f, 1.f));
	glUniform1f(mFetchPresentUniforms[4], clamp<float>(vid_i_whitepoint, 0.f, 5.f));
	if (gles.framebufferFetch == 2)
	{
		typedef void (APIENTRY *FETCHBARRIER)(void);
		((FETCHBARRIER)gles.pFramebufferFetchBarrier)();	// what the frame drew, visible to the read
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
	if (!UsePostProcess())
	{
#ifndef NO_RENDER_BUFFER
		mBuffers->BindCurrentFB();
#endif
		if (afterBloomDrawEndScene2D) afterBloomDrawEndScene2D();
		return;
	}

	// the scene's batched draws first: the effects read what it drew
	if (gl_RenderState.HasPendingBatches()) gl_RenderState.FlushBatches(BB_Immediate);

	if (mBuffers->WindowFrame())
	{
		// a window frame has no pass to run: the weapon and the end scene 2D into the window, then the tonemap as Pass2
		// would have drawn it
		mBuffers->BindCurrentFB();
		if (afterBloomDrawEndScene2D) afterBloomDrawEndScene2D();
		if (gl_RenderState.HasPendingBatches()) gl_RenderState.FlushBatches(BB_Immediate);
		GLPPRenderState renderstate(mBuffers);
		if (renderstate.InPlaceMaps) hw_postprocess.tonemap.Render(&renderstate);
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
		renderstate.FinalOutputToWindow = windowTail && hw_postprocess.EndsWithPass1(&renderstate, CM_DEFAULT, 1.f);
		hw_postprocess.Pass1(&renderstate, fixedcm, sceneWidth, sceneHeight);
	}
	mBuffers->BindCurrentFB();
	if (afterBloomDrawEndScene2D) afterBloomDrawEndScene2D();
	if (gl_RenderState.HasPendingBatches()) gl_RenderState.FlushBatches(BB_Immediate);
	FGLPostProcessState savedState;
	// the window tail: the last pass of Pass2 writes the window, unless the screen stage's shaders come after the
	// 2D (their last one takes it then, CopyToBackbuffer) or a shader reads the last input (it holds Pass2's result)
	renderstate.FinalOutputToWindow = windowTail && !mBuffers->WindowFrame()
		&& !hw_postprocess.customShaders.AnyEnabled("screen") && !hw_postprocess.customShaders.AnyEnabledUsesLastInput();
	// The special colormap (invulnerability) and the flash are applied by the scene shaders
	// already (SetSpecialColormap): not a second time here.
	hw_postprocess.Pass2(&renderstate, CM_DEFAULT, 1.f, sceneWidth, sceneHeight);
}

void FGLRenderer::BlurScene(float gameinfobluramount)
{
	if (!UsePostProcess()) return;

	if (gl_RenderState.HasPendingBatches()) gl_RenderState.FlushBatches(BB_Immediate);
	FGLPostProcessState savedState;
	GLPPRenderState renderstate(mBuffers);
	renderstate.FinalOutputToWindow = mWindowBlurWanted && mBuffers == mScreenBuffers && !mBuffers->WindowFrame();
	hw_postprocess.bloom.RenderBlur(&renderstate, mBuffers->GetSceneWidth(), mBuffers->GetSceneHeight(), gameinfobluramount);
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
	CopyToBackbuffer(nullptr, true);
}

// A wipe's end screen: the frame's 2D and the screen stage of the mods' shaders into the scene texture, what Flush
// has before its copy to the window. Not the copy: the wipe's first frame covers the window before any swap.
void FGLRenderer::FinishFrameInPipeline()
{
	if (mBuffers->WindowFrame())
	{
		Flush();
		return;
	}
	mWindowTailWanted = false;
	screen->Draw2D();
	twod->Clear();
	if (UsePostProcess())
	{
		if (gl_RenderState.HasPendingBatches()) gl_RenderState.FlushBatches(BB_Immediate);
		GLPPRenderState renderstate(mBuffers);
		renderstate.FinalOutputToWindow = false;
		hw_postprocess.customShaders.Run(&renderstate, "screen");
	}
	mBuffers->InvalidateSceneDepth();
}

//-----------------------------------------------------------------------------
//
// Gamma correct while copying to frame buffer
//
//-----------------------------------------------------------------------------

void FGLRenderer::CopyToBackbuffer(const IntRect *bounds, bool applyGamma)
{
	const bool windowTail = mWindowTailWanted && mBuffers == mScreenBuffers;
	mWindowTailWanted = false;	// (a copy outside the frame, the startup screen's, keeps the scene texture)
	if (!bounds && mBuffers->WindowFrame())
	{
		// a window frame, or the post process ended in the window: the 2D into the window, the mapping in place,
		// nothing to copy
		screen->Draw2D();
		twod->Clear();
		if (applyGamma && !framebuffer->IsHWGammaActive()) ColorMapWindowInPlace();
		// a frame drawn before the next BeginFrame (a wipe's, the startup screen's) clears the window again
		mBuffers->SetWindowFrame(true);
		return;
	}
#ifdef NO_RENDER_BUFFER
	mBuffers->BindOutputFB();
#endif
	screen->Draw2D();	// draw all pending 2D stuff before copying the buffer
	twod->Clear();

	if (UsePostProcess())
	{
		// the mods' custom post-process shaders for the whole screen, 2D included; the last one writes the window
		// when the frame allows it (the window tail)
		if (gl_RenderState.HasPendingBatches()) gl_RenderState.FlushBatches(BB_Immediate);
		GLPPRenderState renderstate(mBuffers);
		renderstate.FinalOutputToWindow = !bounds && windowTail && !hw_postprocess.customShaders.AnyEnabledUsesLastInput();
		hw_postprocess.customShaders.Run(&renderstate, "screen");
		if (!bounds && mBuffers->WindowFrame())
		{
			if (applyGamma && !framebuffer->IsHWGammaActive()) ColorMapWindowInPlace();
			mBuffers->SetWindowFrame(true);
			return;
		}
	}

	FGLPostProcessState savedState;
	savedState.SaveTextureBindings(2);

	// Multisampled renderbuffers: resolve now, while the scene frame buffer is current. Resolving
	// after the window pass has started (BindCurrentTexture below) would interrupt it: the blit
	// rebinds frame buffers, so a tiler would write out the window's clear and load it back.
	mBuffers->ResolveScene();
	// The 2D pass was the last one into the scene frame buffer: drop its depth/stencil while it
	// is still the bound one, before a tiler writes them out on the switch to the window.
	if (!bounds) mBuffers->InvalidateSceneDepth();
	mBuffers->BindOutputFB();

	IntRect box;
	if (bounds)
	{
		box = *bounds;
	}
	else
	{
#ifdef ANDROID
		// A full clear tells a tile-based GPU that nothing of the previous frame is needed.
		glDisable(GL_SCISSOR_TEST);
		glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT);
#else
		ClearBorders();
#endif
		box = screen->mOutputLetterbox;
	}

	mBuffers->BindCurrentTexture(0);	// resolves a multisampled scene first
#ifndef NO_RENDER_BUFFER
	DrawPresentTexture(box, applyGamma);
#endif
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

	for (size_t n = 0; n < mPresentShader->Uniforms.mFields.size(); n++)
	{
		UniformFieldDesc desc = mPresentShader->Uniforms.mFields[n];
		int loc = mPresentShader->Uniforms.UniformLocation[n];
		switch (desc.Type)
		{
		case UniformType::Int:
			glUniform1i(loc, *((GLint*)(((char*)(&mPresentShader->Uniforms)) + desc.Offset)));
			break;
		case UniformType::Float:
			glUniform1f(loc, *((GLfloat*)(((char*)(&mPresentShader->Uniforms)) + desc.Offset)));
			break;
		case UniformType::Vec2:
			glUniform2fv(loc,1 , ((GLfloat*)(((char*)(&mPresentShader->Uniforms)) + desc.Offset)));
			break;
		default:
			break;
		}
	}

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
