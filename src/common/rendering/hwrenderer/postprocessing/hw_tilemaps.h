/*
** hw_tilemaps.h
**
** Color maps drawn inside the render pass that made the image (OpenGL ES)
**
**---------------------------------------------------------------------------
**
** Copyright 2025-2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
** The special colormap, the tonemap and FXAA's luma turn each pixel's color into another one: nothing of its neighbours.
** A pass of its own for that writes the whole image out of the tile memory, reads it back as a texture and writes it
** again. With EXT_shader_framebuffer_fetch the draw reads the pixel it covers where it is, in the tile memory, and the
** image never leaves it (PPRenderState::MapInPlace).
**
** Included by the GL and the GLES renderer's post process, each with its own GL functions (as hw_shadowmap_texpath.h).
** The sources are GLSL ES, not files of the pk3: neither the shader managers nor NG-GL4ES's SPIR-V conversion know
** the inout color. Their formulas are those of shaders/pp/colormap.fp, tonemap.fp and fxaa.fp (FXAA_LUMA_PASS).
*/

#pragma once

#include "hwrenderer/postprocessing/hw_postprocess.h"
#include "printf.h"

class TilePixelMaps
{
public:
	enum { PaletteUnit = 0 };

	// fetch: 1 EXT_shader_framebuffer_fetch, 2 the non-coherent one. False: the program does not build on this driver.
	bool Use(PPPixelMap map, int fetch)
	{
		Program &program = programs[(int)map];
		if (program.failed) return false;
		if (program.handle == 0 && !Build(map, fetch, program))
		{
			program.failed = true;
			anyFailed = true;
			return false;
		}
		glUseProgram(program.handle);
		return true;
	}

	void SetColormap(const ColormapUniforms &uniforms)
	{
		const Program &program = programs[(int)PPPixelMap::Colormap];
		glUniform4fv(program.start, 1, &uniforms.MapStart.X);
		glUniform4fv(program.range, 1, &uniforms.MapRange.X);
	}

	// a map that did not build: from then on the effects keep their passes (PPRenderState::InPlaceMaps)
	bool Failed() const { return anyFailed; }

	void Clear()
	{
		for (Program &program : programs)
		{
			if (program.handle != 0) glDeleteProgram(program.handle);
			program = Program();
		}
		anyFailed = false;
	}

private:
	struct Program
	{
		GLuint handle = 0;
		GLint start = -1, range = -1;
		bool failed = false;
	};
	Program programs[(int)PPPixelMap::NumMaps];
	bool anyFailed = false;

	static const char *Body(PPPixelMap map)
	{
		switch (map)
		{
		case PPPixelMap::Colormap:
			return
				"uniform vec4 MapStart;\nuniform vec4 MapRange;\n"
				"void main()\n{\n"
				"	vec3 c = clamp(pow(FragColor.rgb, vec3(MapStart.a)), 0.0, 1.0);\n"
				"	if (MapRange.a == 0.0)\n"
				"	{\n"
				"		float gray = c.r * 0.3 + c.g * 0.56 + c.b * 0.14;\n"
				"		c = clamp(MapStart.rgb + gray * MapRange.rgb, 0.0, 1.0);\n"
				"	}\n"
				"	FragColor.rgb = c;\n"
				"}\n";
		case PPPixelMap::Uncharted2:
			return
				"vec3 Uncharted2Tonemap(vec3 x)\n{\n"
				"	float A = 0.15;\n	float B = 0.50;\n	float C = 0.10;\n	float D = 0.20;\n	float E = 0.02;\n	float F = 0.30;\n"
				"	return ((x * (A * x + C * B) + D * E) / (x * (A * x + B) + D * F)) - E / F;\n"
				"}\n"
				"void main()\n{\n"
				"	vec3 curr = Uncharted2Tonemap(pow(FragColor.rgb, vec3(2.2)));\n"
				"	vec3 whiteScale = vec3(1.0) / Uncharted2Tonemap(vec3(11.2));\n"
				"	FragColor = vec4(pow(max(curr * whiteScale, vec3(0.0)), vec3(1.0 / 2.2)), 1.0);\n"
				"}\n";
		case PPPixelMap::HejlDawson:
			return
				"void main()\n{\n"
				"	vec3 x = max(vec3(0.0), pow(FragColor.rgb, vec3(2.2)) - 0.004);\n"
				"	FragColor = vec4((x * (6.2 * x + 0.5)) / (x * (6.2 * x + 1.7) + 0.06), 1.0);\n"
				"}\n";
		case PPPixelMap::Reinhard:
			return
				"void main()\n{\n"
				"	vec3 c = pow(FragColor.rgb, vec3(2.2));\n"
				"	FragColor = vec4(pow(c / (1.0 + c), vec3(1.0 / 2.2)), 1.0);\n"
				"}\n";
		case PPPixelMap::Linear:
			return
				"void main()\n{\n"
				"	FragColor = vec4(pow(pow(FragColor.rgb, vec3(2.2)), vec3(1.0 / 2.2)), 1.0);\n"
				"}\n";
		case PPPixelMap::Palette:
			return
				"uniform sampler2D PaletteLUT;\n"
				"void main()\n{\n"
				"	ivec3 c = ivec3(clamp(FragColor.rgb, vec3(0.0), vec3(1.0)) * 63.0 + 0.5);\n"
				"	int index = (c.r * 64 + c.g) * 64 + c.b;\n"
				"	FragColor = vec4(texelFetch(PaletteLUT, ivec2(index % 512, index / 512), 0).rgb, 1.0);\n"
				"}\n";
		default:	// PPPixelMap::Luma
			return
				"void main()\n{\n"
				"	FragColor.a = dot(FragColor.rgb, vec3(0.299, 0.587, 0.114));\n"
				"}\n";
		}
	}

	static bool Build(PPPixelMap map, int fetch, Program &program)
	{
		static const char *const names[(int)PPPixelMap::NumMaps] = { "colormap", "Uncharted 2 tonemap", "Hejl Dawson tonemap", "Reinhard tonemap", "linear tonemap", "palette tonemap", "FXAA luma" };
		FString fragment = fetch == 1
			? "#version 300 es\n#extension GL_EXT_shader_framebuffer_fetch : require\n"
			  "precision highp float;\nprecision highp int;\nprecision highp sampler2D;\nlayout(location = 0) inout vec4 FragColor;\n"
			: "#version 300 es\n#extension GL_EXT_shader_framebuffer_fetch_non_coherent : require\n"
			  "precision highp float;\nprecision highp int;\nprecision highp sampler2D;\nlayout(location = 0, noncoherent) inout vec4 FragColor;\n";
		fragment << Body(map);
		const char *sources[2] = {
			"#version 300 es\nin vec4 PositionInProjection;\nvoid main() { gl_Position = PositionInProjection; }\n", fragment.GetChars() };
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
			Printf("The %s did not build as a map drawn in place: it keeps its own pass\n", names[(int)map]);
			if (built != 0) glDeleteProgram(built);
			return false;
		}
		program.handle = built;
		program.start = glGetUniformLocation(built, "MapStart");
		program.range = glGetUniformLocation(built, "MapRange");
		const GLint palette = glGetUniformLocation(built, "PaletteLUT");
		if (palette >= 0)
		{
			glUseProgram(built);
			glUniform1i(palette, PaletteUnit);
		}
		return true;
	}
};
