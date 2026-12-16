/*
** gl_postprocessstate.cpp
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
#include "gl_interface.h"
#include "gl_postprocessstate.h"

namespace OpenGLRenderer
{

//-----------------------------------------------------------------------------
//
// Saves state modified by post processing shaders
//
//-----------------------------------------------------------------------------

FGLPostProcessState *FGLPostProcessState::Outer = nullptr;

FGLPostProcessState::FGLPostProcessState()
{
	if (Outer)
	{
		glActiveTexture(GL_TEXTURE0);
		return;
	}
	Outer = this;
	glGetIntegerv(GL_ACTIVE_TEXTURE, &activeTex);
	glActiveTexture(GL_TEXTURE0);
	SaveTextureBindings(1);

	glGetBooleanv(GL_BLEND, &blendEnabled);
	glGetBooleanv(GL_SCISSOR_TEST, &scissorEnabled);
	glGetBooleanv(GL_DEPTH_TEST, &depthEnabled);
	// The render state applies culling with the next draw that goes through it (SetCulling only
	// marks it): after a model the scene may end with GL_CULL_FACE still on, and a post-process
	// pass would then cull its own screen triangle - nothing drawn into a target whose contents
	// were just invalidated (a pass before the weapon sprites left the world black).
	glGetBooleanv(GL_CULL_FACE, &cullFaceEnabled);
	glGetBooleanv(GL_STENCIL_TEST, &stencilEnabled);
	multisampleEnabled = GL_FALSE;
	if (gl.esversion == 0) glGetBooleanv(GL_MULTISAMPLE, &multisampleEnabled);	// no GL_MULTISAMPLE state in OpenGL ES
	glGetIntegerv(GL_CURRENT_PROGRAM, &currentProgram);
	glGetIntegerv(GL_BLEND_EQUATION_RGB, &blendEquationRgb);
	glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &blendEquationAlpha);
	glGetIntegerv(GL_BLEND_SRC_RGB, &blendSrcRgb);
	glGetIntegerv(GL_BLEND_SRC_ALPHA, &blendSrcAlpha);
	glGetIntegerv(GL_BLEND_DST_RGB, &blendDestRgb);
	glGetIntegerv(GL_BLEND_DST_ALPHA, &blendDestAlpha);

	if (gl.esversion == 0) glDisable(GL_MULTISAMPLE);
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_SCISSOR_TEST);
	glDisable(GL_BLEND);
	glDisable(GL_CULL_FACE);
	glDisable(GL_STENCIL_TEST);
}

void FGLPostProcessState::SaveTextureBindings(unsigned int numUnits)
{
	if (Outer != this)
	{
		Outer->SaveTextureBindings(numUnits);
		return;
	}
	while (textureBinding.Size() < numUnits)
	{
		unsigned int i = textureBinding.Size();

		GLint texture;
		glActiveTexture(GL_TEXTURE0 + i);
		glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
		glBindTexture(GL_TEXTURE_2D, 0);
		textureBinding.Push(texture);

		GLint sampler;
		glGetIntegerv(GL_SAMPLER_BINDING, &sampler);
		glBindSampler(i, 0);
		samplerBinding.Push(sampler);
	}
	glActiveTexture(GL_TEXTURE0);
}

//-----------------------------------------------------------------------------
//
// Restores state at the end of post processing
//
//-----------------------------------------------------------------------------

FGLPostProcessState::~FGLPostProcessState()
{
	if (Outer != this) return;
	Outer = nullptr;
	if (blendEnabled)
		glEnable(GL_BLEND);
	else
		glDisable(GL_BLEND);

	if (scissorEnabled)
		glEnable(GL_SCISSOR_TEST);
	else
		glDisable(GL_SCISSOR_TEST);

	if (depthEnabled)
		glEnable(GL_DEPTH_TEST);
	else
		glDisable(GL_DEPTH_TEST);

	if (cullFaceEnabled)
		glEnable(GL_CULL_FACE);
	if (stencilEnabled)
		glEnable(GL_STENCIL_TEST);

	if (multisampleEnabled)
		if (gl.esversion == 0) glEnable(GL_MULTISAMPLE);
	else
		if (gl.esversion == 0) glDisable(GL_MULTISAMPLE);

	glBlendEquationSeparate(blendEquationRgb, blendEquationAlpha);
	glBlendFuncSeparate(blendSrcRgb, blendDestRgb, blendSrcAlpha, blendDestAlpha);

	glUseProgram(currentProgram);

	// Fully unbind to avoid incomplete texture warnings from Nvidia's driver when gl_debug_level 4 is active
	for (unsigned int i = 0; i < textureBinding.Size(); i++)
	{
		glActiveTexture(GL_TEXTURE0 + i);
		glBindTexture(GL_TEXTURE_2D, 0);
	}

	for (unsigned int i = 0; i < samplerBinding.Size(); i++)
	{
		glBindSampler(i, samplerBinding[i]);
	}

	for (unsigned int i = 0; i < textureBinding.Size(); i++)
	{
		glActiveTexture(GL_TEXTURE0 + i);
		glBindTexture(GL_TEXTURE_2D, textureBinding[i]);
	}

	glActiveTexture(activeTex);
}

}
