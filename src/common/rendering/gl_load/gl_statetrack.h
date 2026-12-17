/*
** gl_statetrack.h
** The GL state the renderers ask the driver for, kept as they set it (both renderers, GL and GLES: they share this
** loader). glGetIntegerv, glGetBooleanv and glIsEnabled answer those values from here and ask the driver for nothing
** else: the post-process state saves (FGLPostProcessState), the frame buffer checks before invalidating depth and the
** binding saves around texture creation asked it 40 to 50 times a frame (2026-12-18).
**
** Per thread (each holds its own context: the main one, the texture upload contexts), from a new context's defaults;
** Reset after a context is made. Every change of a kept value goes through these wrappers: the renderers set GL state
** through this loader only. Off Android, UZD_GLTRACK_CHECK=1 compares every answer with the driver's and prints the
** ones that differ.
*/

#pragma once

#ifdef __cplusplus

#include <string.h>
#if !defined(__ANDROID__)
#include <stdio.h>
#include <stdlib.h>
#endif

struct GLStateTrack
{
	static constexpr int Units = 32;

	GLuint drawFramebuffer = 0, readFramebuffer = 0, renderbuffer = 0, program = 0;
	GLuint activeUnit = 0;
	GLuint texture2D[Units] = {};
	GLuint sampler[Units] = {};
	bool blend = false, scissor = false, depthTest = false, cullFace = false, stencilTest = false;
	bool depthMask = true;
	GLuint stencilWriteMask = ~0u;
	GLint stencilClear = 0;
	GLenum depthFunc = GL_LESS;
	GLenum blendEqRGB = GL_FUNC_ADD, blendEqAlpha = GL_FUNC_ADD;
	GLenum blendSrcRGB = GL_ONE, blendDstRGB = GL_ZERO, blendSrcAlpha = GL_ONE, blendDstAlpha = GL_ZERO;

	static GLStateTrack &Get()
	{
		static thread_local GLStateTrack state;
		return state;
	}
	static void Reset() { Get() = GLStateTrack(); }

	bool *Cap(GLenum cap)
	{
		switch (cap)
		{
		case GL_BLEND: return &blend;
		case GL_SCISSOR_TEST: return &scissor;
		case GL_DEPTH_TEST: return &depthTest;
		case GL_CULL_FACE: return &cullFace;
		case GL_STENCIL_TEST: return &stencilTest;
		default: return nullptr;
		}
	}

	// the kept value of pname, false: not kept here
	bool Lookup(GLenum pname, GLint &value)
	{
		switch (pname)
		{
		case GL_DRAW_FRAMEBUFFER_BINDING: value = (GLint)drawFramebuffer; return true;	// (= GL_FRAMEBUFFER_BINDING)
		case GL_READ_FRAMEBUFFER_BINDING: value = (GLint)readFramebuffer; return true;
		case GL_RENDERBUFFER_BINDING: value = (GLint)renderbuffer; return true;
		case GL_CURRENT_PROGRAM: value = (GLint)program; return true;
		case GL_ACTIVE_TEXTURE: value = (GLint)(GL_TEXTURE0 + activeUnit); return true;
		case GL_TEXTURE_BINDING_2D: if (activeUnit >= (GLuint)Units) return false; value = (GLint)texture2D[activeUnit]; return true;
		case GL_SAMPLER_BINDING: if (activeUnit >= (GLuint)Units) return false; value = (GLint)sampler[activeUnit]; return true;
		case GL_DEPTH_WRITEMASK: value = depthMask; return true;
		case GL_STENCIL_WRITEMASK: value = (GLint)stencilWriteMask; return true;
		case GL_STENCIL_CLEAR_VALUE: value = stencilClear; return true;
		case GL_DEPTH_FUNC: value = (GLint)depthFunc; return true;
		case GL_BLEND_EQUATION_RGB: value = (GLint)blendEqRGB; return true;
		case GL_BLEND_EQUATION_ALPHA: value = (GLint)blendEqAlpha; return true;
		case GL_BLEND_SRC_RGB: value = (GLint)blendSrcRGB; return true;
		case GL_BLEND_DST_RGB: value = (GLint)blendDstRGB; return true;
		case GL_BLEND_SRC_ALPHA: value = (GLint)blendSrcAlpha; return true;
		case GL_BLEND_DST_ALPHA: value = (GLint)blendDstAlpha; return true;
		default:
			if (bool *c = Cap(pname)) { value = *c; return true; }
			return false;
		}
	}

#if !defined(__ANDROID__)
	static bool Checking()
	{
		static const bool check = getenv("UZD_GLTRACK_CHECK") != nullptr;
		return check;
	}
	static void Check(GLenum pname, GLint kept)
	{
		GLint real = 0;
		_ptrc_glGetIntegerv(pname, &real);
		if (real != kept && !(pname == GL_STENCIL_WRITEMASK && (real & 0xff) == (kept & 0xff)))
			fprintf(stderr, "GLTRACK pname 0x%x kept %d driver %d\n", pname, kept, real);
	}
#endif
};

namespace GLStateTrackCalls
{
	inline void BindFramebuffer(GLenum target, GLuint framebuffer)
	{
		auto &s = GLStateTrack::Get();
		if (target == GL_FRAMEBUFFER || target == GL_DRAW_FRAMEBUFFER) s.drawFramebuffer = framebuffer;
		if (target == GL_FRAMEBUFFER || target == GL_READ_FRAMEBUFFER) s.readFramebuffer = framebuffer;
		_ptrc_glBindFramebuffer(target, framebuffer);
	}
	inline void DeleteFramebuffers(GLsizei n, const GLuint *framebuffers)
	{
		auto &s = GLStateTrack::Get();
		for (GLsizei i = 0; i < n; i++)
		{
			if (framebuffers[i] == 0) continue;
			if (s.drawFramebuffer == framebuffers[i]) s.drawFramebuffer = 0;
			if (s.readFramebuffer == framebuffers[i]) s.readFramebuffer = 0;
		}
		_ptrc_glDeleteFramebuffers(n, framebuffers);
	}
	inline void BindRenderbuffer(GLenum target, GLuint renderbuffer)
	{
		if (target == GL_RENDERBUFFER) GLStateTrack::Get().renderbuffer = renderbuffer;
		_ptrc_glBindRenderbuffer(target, renderbuffer);
	}
	inline void DeleteRenderbuffers(GLsizei n, const GLuint *renderbuffers)
	{
		auto &s = GLStateTrack::Get();
		for (GLsizei i = 0; i < n; i++) if (renderbuffers[i] != 0 && s.renderbuffer == renderbuffers[i]) s.renderbuffer = 0;
		_ptrc_glDeleteRenderbuffers(n, renderbuffers);
	}
	inline void ActiveTexture(GLenum texture)
	{
		GLStateTrack::Get().activeUnit = texture - GL_TEXTURE0;
		_ptrc_glActiveTexture(texture);
	}
	inline void BindTexture(GLenum target, GLuint texture)
	{
		auto &s = GLStateTrack::Get();
		if (target == GL_TEXTURE_2D && s.activeUnit < (GLuint)GLStateTrack::Units) s.texture2D[s.activeUnit] = texture;
		_ptrc_glBindTexture(target, texture);
	}
	inline void DeleteTextures(GLsizei n, const GLuint *textures)
	{
		auto &s = GLStateTrack::Get();
		for (GLsizei i = 0; i < n; i++)
		{
			if (textures[i] == 0) continue;
			for (auto &t : s.texture2D) if (t == textures[i]) t = 0;
		}
		_ptrc_glDeleteTextures(n, textures);
	}
	inline void BindSampler(GLuint unit, GLuint sampler)
	{
		if (unit < (GLuint)GLStateTrack::Units) GLStateTrack::Get().sampler[unit] = sampler;
		_ptrc_glBindSampler(unit, sampler);
	}
	inline void DeleteSamplers(GLsizei n, const GLuint *samplers)
	{
		auto &s = GLStateTrack::Get();
		for (GLsizei i = 0; i < n; i++)
		{
			if (samplers[i] == 0) continue;
			for (auto &t : s.sampler) if (t == samplers[i]) t = 0;
		}
		_ptrc_glDeleteSamplers(n, samplers);
	}
	inline void UseProgram(GLuint program)
	{
		GLStateTrack::Get().program = program;
		_ptrc_glUseProgram(program);
	}
	inline void Enable(GLenum cap)
	{
		if (bool *c = GLStateTrack::Get().Cap(cap)) *c = true;
		_ptrc_glEnable(cap);
	}
	inline void Disable(GLenum cap)
	{
		if (bool *c = GLStateTrack::Get().Cap(cap)) *c = false;
		_ptrc_glDisable(cap);
	}
	inline void DepthMask(GLboolean flag)
	{
		GLStateTrack::Get().depthMask = flag != GL_FALSE;
		_ptrc_glDepthMask(flag);
	}
	inline void StencilMask(GLuint mask)
	{
		GLStateTrack::Get().stencilWriteMask = mask;
		_ptrc_glStencilMask(mask);
	}
	inline void StencilMaskSeparate(GLenum face, GLuint mask)
	{
		if (face == GL_FRONT || face == GL_FRONT_AND_BACK) GLStateTrack::Get().stencilWriteMask = mask;
		_ptrc_glStencilMaskSeparate(face, mask);
	}
	inline void ClearStencil(GLint s)
	{
		GLStateTrack::Get().stencilClear = s;
		_ptrc_glClearStencil(s);
	}
	inline void DepthFunc(GLenum func)
	{
		GLStateTrack::Get().depthFunc = func;
		_ptrc_glDepthFunc(func);
	}
	inline void BlendEquation(GLenum mode)
	{
		auto &s = GLStateTrack::Get();
		s.blendEqRGB = s.blendEqAlpha = mode;
		_ptrc_glBlendEquation(mode);
	}
	inline void BlendEquationSeparate(GLenum modeRGB, GLenum modeAlpha)
	{
		auto &s = GLStateTrack::Get();
		s.blendEqRGB = modeRGB;
		s.blendEqAlpha = modeAlpha;
		_ptrc_glBlendEquationSeparate(modeRGB, modeAlpha);
	}
	inline void BlendFunc(GLenum sfactor, GLenum dfactor)
	{
		auto &s = GLStateTrack::Get();
		s.blendSrcRGB = s.blendSrcAlpha = sfactor;
		s.blendDstRGB = s.blendDstAlpha = dfactor;
		_ptrc_glBlendFunc(sfactor, dfactor);
	}
	inline void BlendFuncSeparate(GLenum srcRGB, GLenum dstRGB, GLenum srcAlpha, GLenum dstAlpha)
	{
		auto &s = GLStateTrack::Get();
		s.blendSrcRGB = srcRGB;
		s.blendDstRGB = dstRGB;
		s.blendSrcAlpha = srcAlpha;
		s.blendDstAlpha = dstAlpha;
		_ptrc_glBlendFuncSeparate(srcRGB, dstRGB, srcAlpha, dstAlpha);
	}
	inline void GetIntegerv(GLenum pname, GLint *data)
	{
		GLint v;
		if (data && GLStateTrack::Get().Lookup(pname, v))
		{
#if !defined(__ANDROID__)
			if (GLStateTrack::Checking()) GLStateTrack::Check(pname, v);
#endif
			*data = v;
			return;
		}
		_ptrc_glGetIntegerv(pname, data);
	}
	inline void GetBooleanv(GLenum pname, GLboolean *data)
	{
		GLint v;
		if (data && GLStateTrack::Get().Lookup(pname, v))
		{
#if !defined(__ANDROID__)
			if (GLStateTrack::Checking()) GLStateTrack::Check(pname, v);
#endif
			*data = v ? GL_TRUE : GL_FALSE;
			return;
		}
		_ptrc_glGetBooleanv(pname, data);
	}
	inline GLboolean IsEnabled(GLenum cap)
	{
		if (bool *c = GLStateTrack::Get().Cap(cap))
		{
#if !defined(__ANDROID__)
			if (GLStateTrack::Checking()) GLStateTrack::Check(cap, *c);
#endif
			return *c ? GL_TRUE : GL_FALSE;
		}
		return _ptrc_glIsEnabled(cap);
	}
}

#undef glBindFramebuffer
#define glBindFramebuffer GLStateTrackCalls::BindFramebuffer
#undef glDeleteFramebuffers
#define glDeleteFramebuffers GLStateTrackCalls::DeleteFramebuffers
#undef glBindRenderbuffer
#define glBindRenderbuffer GLStateTrackCalls::BindRenderbuffer
#undef glDeleteRenderbuffers
#define glDeleteRenderbuffers GLStateTrackCalls::DeleteRenderbuffers
#undef glActiveTexture
#define glActiveTexture GLStateTrackCalls::ActiveTexture
#undef glBindTexture
#define glBindTexture GLStateTrackCalls::BindTexture
#undef glDeleteTextures
#define glDeleteTextures GLStateTrackCalls::DeleteTextures
#undef glBindSampler
#define glBindSampler GLStateTrackCalls::BindSampler
#undef glDeleteSamplers
#define glDeleteSamplers GLStateTrackCalls::DeleteSamplers
#undef glUseProgram
#define glUseProgram GLStateTrackCalls::UseProgram
#undef glEnable
#define glEnable GLStateTrackCalls::Enable
#undef glDisable
#define glDisable GLStateTrackCalls::Disable
#undef glDepthMask
#define glDepthMask GLStateTrackCalls::DepthMask
#undef glStencilMask
#define glStencilMask GLStateTrackCalls::StencilMask
#undef glStencilMaskSeparate
#define glStencilMaskSeparate GLStateTrackCalls::StencilMaskSeparate
#undef glClearStencil
#define glClearStencil GLStateTrackCalls::ClearStencil
#undef glDepthFunc
#define glDepthFunc GLStateTrackCalls::DepthFunc
#undef glBlendEquation
#define glBlendEquation GLStateTrackCalls::BlendEquation
#undef glBlendEquationSeparate
#define glBlendEquationSeparate GLStateTrackCalls::BlendEquationSeparate
#undef glBlendFunc
#define glBlendFunc GLStateTrackCalls::BlendFunc
#undef glBlendFuncSeparate
#define glBlendFuncSeparate GLStateTrackCalls::BlendFuncSeparate
#undef glGetIntegerv
#define glGetIntegerv GLStateTrackCalls::GetIntegerv
#undef glGetBooleanv
#define glGetBooleanv GLStateTrackCalls::GetBooleanv
#undef glIsEnabled
#define glIsEnabled GLStateTrackCalls::IsEnabled

#endif // __cplusplus
