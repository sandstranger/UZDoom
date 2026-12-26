/*
** hw_shadowmap_texpath.h
** The dynamic light shadow maps without storage buffers, for tile based GPUs: the GL renderer on OpenGL ES 3.2 and
** the GLES renderer. Included by each backend after its own GL loader (both name the GL functions the same way).
**
** The level's AABB tree and its lines go to RGBA32F textures (1024 texels wide; a node is 2 texels) when they change,
** the rows' lights to a Rows() x 1 RGBA32F texture, and shaders/pp/shadowmap_tex.fp traces only the dirty rows of
** the R16F shadow map (IShadowMap::DirtyRows) in one instanced draw (a strip a row high per dirty row, RowsVertexShader,
** no vertex attributes), in a render pass of its own before the main view's scene: no storage buffer, no side effect
** in a fragment shader, the target invalidated instead of loaded when every row in use is traced again. Nothing at all
** happens in a frame whose lights did not change.
**
**---------------------------------------------------------------------------
**
** Copyright 2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
*/

#pragma once

#include <algorithm>
#include <string.h>
#include "hw_shadowmap.h"
#include "tarray.h"

struct HWShadowMapTexPath
{
	static constexpr int ROWS = 256;		// the lights in view that get shadows (IShadowMap::SetRows)
	static constexpr int TREE_WIDTH = 1024;	// as shadowmap_tex.fp's treeTexel

	GLuint shadowTex = 0, shadowFB = 0, nodesTex = 0, linesTex = 0, lightsTex = 0;
	// the instanced draw: its vertex array object, with the dirty row numbers as an integer attribute per instance
	GLuint rowsVAO = 0, rowsBuffer = 0;
	int width = 0, nodesCount = 0;
	int draws = 0;			// draws of the last update, for 'stat shadowmap'
	TArray<float> scratch;
	int rowList[ROWS];

	// The vertex shader of the pass (desktop GLSL like the post-process effects, with shaders/pp/shadowmap_tex.fp):
	// instance i is a strip over row Row of the shadow map (an attribute with divisor 1), the triangle strip of its
	// four vertices made of gl_VertexID. Not a uniform: the GL renderer's SPIR-V conversion gives the loose uniforms of
	// each stage locations from 0, which a uniform of the vertex stage alone would share with the fragment stage's.
	static constexpr const char *RowsVertexShader =
		"layout(location = 0) in int Row;\n"
		"layout(location = 0) out vec2 TexCoord;\n"
		"void main()\n"
		"{\n"
		"	float x = (gl_VertexID & 1) != 0 ? 1.0 : -1.0;\n"
		"	float y = float(Row + (gl_VertexID >> 1)) * (2.0 / 256.0) - 1.0;\n"
		"	gl_Position = vec4(x, y, 0.0, 1.0);\n"
		"	TexCoord = vec2(x * 0.5 + 0.5, 0.0);\n"
		"}\n";
	static_assert(ROWS == 256, "RowsVertexShader maps the rows of a 256 row texture");

	// the instanced draw needs the vertex attribute binding API (OpenGL ES 3.1, desktop GL 4.3): its buffer never takes
	// the GL_ARRAY_BUFFER binding the renderers keep track of
	static bool InstancingAvailable()
	{
		return glVertexAttribIFormat != nullptr && glVertexAttribBinding != nullptr && glVertexBindingDivisor != nullptr && glBindVertexBuffer != nullptr;
	}

	// The shadow map texture for the quality: true if it was made anew, then every row must be traced again
	// (call before IShadowMap::PerformUpdate: IShadowMap::InvalidateRows)
	bool Prepare(int quality)
	{
		if (shadowTex != 0 && width == quality) return false;
		if (shadowFB) glDeleteFramebuffers(1, &shadowFB);
		if (shadowTex) glDeleteTextures(1, &shadowTex);
		width = quality;
		glGenTextures(1, &shadowTex);
		glBindTexture(GL_TEXTURE_2D, shadowTex);
		// distances, not their squares (these reach past a half float's 65504 at 256 units): see shadowmap_tex.fp
		glTexImage2D(GL_TEXTURE_2D, 0, GL_R16F, width, ROWS, 0, GL_RED, GL_FLOAT, nullptr);
		SetNearest();
		glGenFramebuffers(1, &shadowFB);
		glBindFramebuffer(GL_FRAMEBUFFER, shadowFB);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, shadowTex, 0);
		return true;
	}

	// the tree, when it is new or its polyobject lines moved (the texture unit 0 active, its binding changed)
	void UploadTree(const hwrenderer::LevelAABBTree *tree)
	{
		nodesCount = (int)tree->NodesCount();
		auto nodes = (const hwrenderer::AABBTreeNode *)tree->Nodes();
		int nodeTexels = nodesCount * 2;
		int nodeRows = (nodeTexels + TREE_WIDTH - 1) / TREE_WIDTH;
		scratch.Resize(nodeRows * TREE_WIDTH * 4);
		memset(scratch.Data(), 0, scratch.Size() * sizeof(float));
		for (int i = 0; i < nodesCount; i++)
		{
			float *t = &scratch[i * 8];
			t[0] = nodes[i].aabb_left;
			t[1] = nodes[i].aabb_top;
			t[2] = nodes[i].aabb_right;
			t[3] = nodes[i].aabb_bottom;
			t[4] = (float)nodes[i].left_node;
			t[5] = (float)nodes[i].right_node;
			t[6] = (float)nodes[i].line_index;
			t[7] = 0.f;
		}
		UploadFloatTexture(nodesTex, TREE_WIDTH, nodeRows, scratch.Data());

		int linesCount = (int)(tree->LinesSize() / sizeof(hwrenderer::AABBTreeLine));
		int lineRows = (std::max(linesCount, 1) + TREE_WIDTH - 1) / TREE_WIDTH;
		scratch.Resize(lineRows * TREE_WIDTH * 4);
		memset(scratch.Data(), 0, scratch.Size() * sizeof(float));
		if (linesCount > 0) memcpy(scratch.Data(), tree->Lines(), linesCount * sizeof(hwrenderer::AABBTreeLine));
		UploadFloatTexture(linesTex, TREE_WIDTH, lineRows, scratch.Data());
	}

	// the rows' lights (Rows() x (x, y, z, radius)); the texture unit 0 active, its binding changed
	void UploadLights(const float *data)
	{
		if (lightsTex == 0)
		{
			UploadFloatTexture(lightsTex, ROWS, 1, data);
		}
		else
		{
			glBindTexture(GL_TEXTURE_2D, lightsTex);
			glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, ROWS, 1, GL_RGBA, GL_FLOAT, data);
		}
	}

	// The draw of the dirty rows, with the pass shader bound and the textures at their units: the frame buffer bound,
	// every state the pass does not want off, the viewport set. instanced: the program of RowsVertexShader, one
	// instanced draw for all rows (the renderer's vertex array object bound again after it); else the program of the
	// screen quad, a scissored draw (drawQuad) for each run of consecutive rows.
	template<class DrawQuad>
	void DrawRows(const TArray<int> &dirty, bool allRowsInUse, bool instanced, GLuint rendererVAO, DrawQuad drawQuad)
	{
		glBindFramebuffer(GL_FRAMEBUFFER, shadowFB);
		if (allRowsInUse)
		{
			// every row that is sampled is traced again: nothing to load from memory
			const GLenum attachment = GL_COLOR_ATTACHMENT0;
			glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &attachment);
		}
		glViewport(0, 0, width, ROWS);
		draws = 0;
		if (instanced)
		{
			const int count = std::min((int)dirty.Size(), ROWS);
			for (int i = 0; i < count; i++) rowList[i] = dirty[i];
			if (rowsVAO == 0)
			{
				glGenBuffers(1, &rowsBuffer);
				glGenVertexArrays(1, &rowsVAO);
				glBindVertexArray(rowsVAO);
				glEnableVertexAttribArray(0);
				glVertexAttribIFormat(0, 1, GL_INT, 0);
				glVertexAttribBinding(0, 0);
				glVertexBindingDivisor(0, 1);
				glBindVertexBuffer(0, rowsBuffer, 0, sizeof(int));
			}
			else glBindVertexArray(rowsVAO);
			// (a new store each time: the draw of an earlier frame may still read the old one)
			glBindBuffer(GL_COPY_WRITE_BUFFER, rowsBuffer);
			glBufferData(GL_COPY_WRITE_BUFFER, count * sizeof(int), rowList, GL_STREAM_DRAW);
			glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
			glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, count);
			glBindVertexArray(rendererVAO);
			draws = 1;
			return;
		}
		glEnable(GL_SCISSOR_TEST);
		for (unsigned i = 0; i < dirty.Size();)
		{
			// the runs of consecutive rows
			int first = dirty[i], last = first;
			unsigned j = i + 1;
			while (j < dirty.Size() && dirty[j] == last + 1) last = dirty[j++];
			glScissor(0, first, width, last - first + 1);
			drawQuad();
			draws++;
			i = j;
		}
		glDisable(GL_SCISSOR_TEST);
	}

	void Destroy()
	{
		if (rowsVAO) glDeleteVertexArrays(1, &rowsVAO);
		if (rowsBuffer) glDeleteBuffers(1, &rowsBuffer);
		rowsVAO = rowsBuffer = 0;
		if (shadowFB) glDeleteFramebuffers(1, &shadowFB);
		GLuint textures[] = { shadowTex, nodesTex, linesTex, lightsTex };
		glDeleteTextures(4, textures);
		shadowTex = shadowFB = nodesTex = linesTex = lightsTex = 0;
		width = 0;
	}

private:
	static void SetNearest()
	{
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	}

	static void UploadFloatTexture(GLuint &tex, int w, int h, const float *data)
	{
		if (tex == 0) glGenTextures(1, &tex);
		glBindTexture(GL_TEXTURE_2D, tex);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, w, h, 0, GL_RGBA, GL_FLOAT, data);
		SetNearest();
	}
};
