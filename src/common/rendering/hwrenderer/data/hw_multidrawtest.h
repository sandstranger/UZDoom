#pragma once

/*
** hw_multidrawtest.h
** The multi draw indirect check of both OpenGL ES renderers (gl_interface.cpp, gles_system.cpp):
** included after the renderer's own GL loader, it uses its gl* names.
**
** A context that lists GL_EXT_multi_draw_indirect (and GL_EXT_base_instance) and hands out the entry
** points still has to draw them right: a native driver may get the offsets of the commands wrong, and
** ANGLE emulates them on a Vulkan device without multiDrawIndirect / drawIndirectFirstInstance. Before
** the renderer uses them, HW_TestMultiDrawIndirect draws commands of both kinds into an 8 x 1 target and
** reads it back: glMultiDrawElementsIndirectEXT with firstIndex and baseVertex, glMultiDrawArraysIndirectEXT
** with first, and with baseInstance each command's own value from an instanced attribute (the value the
** batching's per-instance data comes from, FInstanceGPU). It runs once, when the context is made, and leaves
** the GL state as it found it.
*/

#include <stdint.h>
#include <string.h>

#if defined(_WIN32)
#define HW_MDI_APIENTRY __stdcall
#else
#define HW_MDI_APIENTRY
#endif

struct HWDrawElementsIndirectCommand
{
	uint32_t count;
	uint32_t instanceCount;
	uint32_t firstIndex;
	int32_t baseVertex;
	uint32_t baseInstance;		// GL_EXT_base_instance; must be 0 without it
};

struct HWDrawArraysIndirectCommand
{
	uint32_t count;
	uint32_t instanceCount;
	uint32_t first;
	uint32_t baseInstance;		// GL_EXT_base_instance; must be 0 without it
};

static GLuint HW_MDITestShader(GLenum type, const char *source)
{
	GLuint shader = glCreateShader(type);
	glShaderSource(shader, 1, &source, nullptr);
	glCompileShader(shader);
	GLint ok = 0;
	glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
	if (!ok)
	{
		glDeleteShader(shader);
		return 0;
	}
	return shader;
}

// nullptr: the commands drew what they should (with baseInstance: each its own instance's value too); else why not
static const char *HW_TestMultiDrawIndirect(void *pMultiDrawArraysIndirect, void *pMultiDrawElementsIndirect, bool baseInstance)
{
	typedef void (HW_MDI_APIENTRY *MultiDrawArraysIndirectProc)(GLenum mode, const void *indirect, GLsizei drawcount, GLsizei stride);
	typedef void (HW_MDI_APIENTRY *MultiDrawElementsIndirectProc)(GLenum mode, GLenum type, const void *indirect, GLsizei drawcount, GLsizei stride);
	auto multiDrawArrays = (MultiDrawArraysIndirectProc)pMultiDrawArraysIndirect;
	auto multiDrawElements = (MultiDrawElementsIndirectProc)pMultiDrawElementsIndirect;
	if (multiDrawArrays == nullptr || multiDrawElements == nullptr) return "no entry points";

	// GLSL ES 3.20 on OpenGL ES, GLSL 3.30 on desktop GL (4.3+)
	const char *glversion = (const char *)glGetString(GL_VERSION);
	const bool es = glversion && strncmp(glversion, "OpenGL ES", 9) == 0;
	const char *vertexSource = es ?
		"#version 320 es\n"
		"layout(location = 0) in vec2 aPos;\n"
		"layout(location = 1) in float aValue;\n"
		"flat out float vValue;\n"
		"void main() { gl_Position = vec4(aPos, 0.0, 1.0); vValue = aValue; }\n" :
		"#version 330 core\n"
		"layout(location = 0) in vec2 aPos;\n"
		"layout(location = 1) in float aValue;\n"
		"flat out float vValue;\n"
		"void main() { gl_Position = vec4(aPos, 0.0, 1.0); vValue = aValue; }\n";
	const char *fragmentSource = es ?
		"#version 320 es\n"
		"precision highp float;\n"
		"flat in float vValue;\n"
		"layout(location = 0) out vec4 fragColor;\n"
		"void main() { fragColor = vec4(vValue / 255.0, 0.0, 0.0, 1.0); }\n" :
		"#version 330 core\n"
		"flat in float vValue;\n"
		"layout(location = 0) out vec4 fragColor;\n"
		"void main() { fragColor = vec4(vValue / 255.0, 0.0, 0.0, 1.0); }\n";

	// what is bound now, put back at the end
	GLint oldFramebuffer = 0, oldProgram = 0, oldVao = 0, oldArrayBuffer = 0, oldIndirect = 0, oldTexture = 0, oldViewport[4] = {};
	glGetIntegerv(GL_FRAMEBUFFER_BINDING, &oldFramebuffer);
	glGetIntegerv(GL_CURRENT_PROGRAM, &oldProgram);
	glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &oldVao);
	glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &oldArrayBuffer);
	glGetIntegerv(GL_DRAW_INDIRECT_BUFFER_BINDING, &oldIndirect);
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &oldTexture);
	glGetIntegerv(GL_VIEWPORT, oldViewport);
	const GLenum caps[5] = { GL_SCISSOR_TEST, GL_DEPTH_TEST, GL_STENCIL_TEST, GL_BLEND, GL_CULL_FACE };
	GLboolean oldCaps[5], oldColorMask[4];
	GLfloat oldClearColor[4];
	for (int i = 0; i < 5; i++) oldCaps[i] = glIsEnabled(caps[i]);
	glGetBooleanv(GL_COLOR_WRITEMASK, oldColorMask);
	glGetFloatv(GL_COLOR_CLEAR_VALUE, oldClearColor);
	while (glGetError() != GL_NO_ERROR) {}

	const char *failure = nullptr;
	GLuint vs = HW_MDITestShader(GL_VERTEX_SHADER, vertexSource);
	GLuint fs = HW_MDITestShader(GL_FRAGMENT_SHADER, fragmentSource);
	GLuint program = 0;
	if (vs && fs)
	{
		program = glCreateProgram();
		glAttachShader(program, vs);
		glAttachShader(program, fs);
		glLinkProgram(program);
		GLint linked = 0;
		glGetProgramiv(program, GL_LINK_STATUS, &linked);
		if (!linked) failure = "test program did not link";
	}
	else failure = "test shaders did not compile";
	if (vs) glDeleteShader(vs);
	if (fs) glDeleteShader(fs);

	GLuint texture = 0, framebuffer = 0, vao = 0, buffers[4] = {};
	if (failure == nullptr)
	{
		glGenTextures(1, &texture);
		glBindTexture(GL_TEXTURE_2D, texture);
		glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 8, 1);
		glGenFramebuffers(1, &framebuffer);
		glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
		if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) failure = "test target incomplete";
	}
	if (failure == nullptr)
	{
		// a thin triangle over each pixel's centre: vertices 3i..3i+2 cover pixel i
		float positions[8 * 6];
		float vertexValues[8 * 3];
		for (int i = 0; i < 8; i++)
		{
			const float x0 = -1.f + 0.25f * i, x1 = x0 + 0.25f;
			const float tri[6] = { x0, -3.f, x1, 1.f, x0, 3.f };
			memcpy(&positions[i * 6], tri, sizeof(tri));
			for (int k = 0; k < 3; k++) vertexValues[i * 3 + k] = 10.f * (i + 1);
		}
		uint32_t indexes[8 * 3];
		for (int i = 0; i < 24; i++) indexes[i] = i;
		float instanceValues[8];
		for (int i = 0; i < 8; i++) instanceValues[i] = 10.f * (i + 1);
		const uint32_t instanceOf[2][2] = { { baseInstance ? 2u : 0u, baseInstance ? 4u : 0u }, { baseInstance ? 6u : 0u, baseInstance ? 1u : 0u } };
		const HWDrawElementsIndirectCommand elements[2] = {
			{ 3, 1, 3, 0, instanceOf[0][0] },	// indexes 3..5: pixel 1
			{ 3, 1, 0, 9, instanceOf[0][1] },	// indexes 0..2 + base vertex 9: pixel 3
		};
		const HWDrawArraysIndirectCommand arrays[2] = {
			{ 3, 1, 15, instanceOf[1][0] },	// pixel 5
			{ 3, 1, 21, instanceOf[1][1] },	// pixel 7
		};

		glGenVertexArrays(1, &vao);
		glBindVertexArray(vao);
		glGenBuffers(4, buffers);
		glBindBuffer(GL_ARRAY_BUFFER, buffers[0]);
		glBufferData(GL_ARRAY_BUFFER, sizeof(positions), positions, GL_STATIC_DRAW);
		glEnableVertexAttribArray(0);
		glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
		glBindBuffer(GL_ARRAY_BUFFER, buffers[1]);
		if (baseInstance)
		{
			// each command's value from its base instance
			glBufferData(GL_ARRAY_BUFFER, sizeof(instanceValues), instanceValues, GL_STATIC_DRAW);
			glVertexAttribPointer(1, 1, GL_FLOAT, GL_FALSE, 0, nullptr);
			glVertexAttribDivisor(1, 1);
		}
		else
		{
			glBufferData(GL_ARRAY_BUFFER, sizeof(vertexValues), vertexValues, GL_STATIC_DRAW);
			glVertexAttribPointer(1, 1, GL_FLOAT, GL_FALSE, 0, nullptr);
		}
		glEnableVertexAttribArray(1);
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buffers[2]);
		glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(indexes), indexes, GL_STATIC_DRAW);
		glBindBuffer(GL_DRAW_INDIRECT_BUFFER, buffers[3]);
		glBufferData(GL_DRAW_INDIRECT_BUFFER, sizeof(elements) + sizeof(arrays), nullptr, GL_STATIC_DRAW);
		glBufferSubData(GL_DRAW_INDIRECT_BUFFER, 0, sizeof(elements), elements);
		glBufferSubData(GL_DRAW_INDIRECT_BUFFER, sizeof(elements), sizeof(arrays), arrays);

		glViewport(0, 0, 8, 1);
		glDisable(GL_SCISSOR_TEST);
		glDisable(GL_DEPTH_TEST);
		glDisable(GL_STENCIL_TEST);
		glDisable(GL_BLEND);
		glDisable(GL_CULL_FACE);
		glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
		glClearColor(0.f, 0.f, 0.f, 0.f);
		glClear(GL_COLOR_BUFFER_BIT);
		glUseProgram(program);
		multiDrawElements(GL_TRIANGLES, GL_UNSIGNED_INT, nullptr, 2, sizeof(HWDrawElementsIndirectCommand));
		multiDrawArrays(GL_TRIANGLES, (const void *)(uintptr_t)sizeof(elements), 2, sizeof(HWDrawArraysIndirectCommand));

		uint8_t pixels[8 * 4] = {};
		glReadPixels(0, 0, 8, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
		if (glGetError() != GL_NO_ERROR) failure = "GL error";
		else
		{
			// pixels 1, 3, 5, 7 drawn, the others not
			const int expected[8] = { 0,
				baseInstance ? 30 : 20, 0,
				baseInstance ? 50 : 40, 0,
				baseInstance ? 70 : 60, 0,
				baseInstance ? 20 : 80 };
			for (int i = 0; i < 8 && failure == nullptr; i++)
			{
				const int red = pixels[i * 4], alpha = pixels[i * 4 + 3];
				if (expected[i] == 0 ? (alpha != 0) : (alpha != 255 || red < expected[i] - 1 || red > expected[i] + 1))
					failure = baseInstance ? "the commands' base instances came out wrong" : "the commands drew the wrong vertices";
			}
		}
		if (baseInstance) glVertexAttribDivisor(1, 0);
	}

	// as it was
	glBindVertexArray((GLuint)oldVao);
	glBindBuffer(GL_ARRAY_BUFFER, (GLuint)oldArrayBuffer);
	glBindBuffer(GL_DRAW_INDIRECT_BUFFER, (GLuint)oldIndirect);
	glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)oldFramebuffer);
	glBindTexture(GL_TEXTURE_2D, (GLuint)oldTexture);
	glUseProgram((GLuint)oldProgram);
	glViewport(oldViewport[0], oldViewport[1], oldViewport[2], oldViewport[3]);
	for (int i = 0; i < 5; i++)
	{
		if (oldCaps[i]) glEnable(caps[i]);
		else glDisable(caps[i]);
	}
	glColorMask(oldColorMask[0], oldColorMask[1], oldColorMask[2], oldColorMask[3]);
	glClearColor(oldClearColor[0], oldClearColor[1], oldClearColor[2], oldClearColor[3]);
	if (vao) glDeleteVertexArrays(1, &vao);
	if (buffers[0]) glDeleteBuffers(4, buffers);
	if (framebuffer) glDeleteFramebuffers(1, &framebuffer);
	if (texture) glDeleteTextures(1, &texture);
	if (program) glDeleteProgram(program);
	while (glGetError() != GL_NO_ERROR) {}
	return failure;
}
