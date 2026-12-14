/*
** hw_shadowmap_texpath.h
** The dynamic light shadow maps without storage buffers, for tile based GPUs: the GL renderer on OpenGL ES 3.2 and
** the GLES renderer. Included by each backend after its own GL loader (both name the GL functions the same way).
**
** The level's AABB tree and its lines go to RGBA32F textures (1024 texels wide; a node is 2 texels) when they change,
** the rows' lights to a Rows() x 1 RGBA32F texture, and shaders/pp/shadowmap_tex.fp traces only the dirty rows of
** the R32F shadow map (IShadowMap::DirtyRows), each run of rows one scissored draw, in a render pass of its own at
** the start of the frame: no storage buffer, no side effect in a fragment shader, the target invalidated instead
** of loaded when every row in use is traced again. Nothing at all happens in a frame whose lights did not change.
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
	int width = 0, nodesCount = 0;
	TArray<float> scratch;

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
		glTexImage2D(GL_TEXTURE_2D, 0, GL_R32F, width, ROWS, 0, GL_RED, GL_FLOAT, nullptr);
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

	// The scissored draws of the dirty rows, with the pass shader bound and the textures at their units: the frame
	// buffer bound, every state the pass does not want off, the viewport set. drawQuad draws the screen triangle.
	template<class DrawQuad>
	void DrawRows(const TArray<int> &dirty, bool allRowsInUse, DrawQuad drawQuad)
	{
		glBindFramebuffer(GL_FRAMEBUFFER, shadowFB);
		if (allRowsInUse)
		{
			// every row that is sampled is traced again: nothing to load from memory
			const GLenum attachment = GL_COLOR_ATTACHMENT0;
			glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &attachment);
		}
		glViewport(0, 0, width, ROWS);
		glEnable(GL_SCISSOR_TEST);
		for (unsigned i = 0; i < dirty.Size();)
		{
			// the runs of consecutive rows
			int first = dirty[i], last = first;
			unsigned j = i + 1;
			while (j < dirty.Size() && dirty[j] == last + 1) last = dirty[j++];
			glScissor(0, first, width, last - first + 1);
			drawQuad();
			i = j;
		}
		glDisable(GL_SCISSOR_TEST);
	}

	void Destroy()
	{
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
