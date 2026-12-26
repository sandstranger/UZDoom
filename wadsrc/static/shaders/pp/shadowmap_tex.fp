/*
** shadowmap_tex.fp
** The 1D shadow maps of the dynamic lights without storage buffers (GLES 3.2 and the GLES renderer): what
** shadowmap.fp does, with the level's AABB tree, its lines and the lights in float textures read by texelFetch.
** Only the rows of lights that changed are drawn (scissored): a row is a light, a column a ray direction.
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
*/

layout(location=0) in vec2 TexCoord;
layout(location=0) out vec4 FragColor;

uniform sampler2D NodesTex;		// 2 texels a node: (min.xy, max.xy), (left, right, line index or -1, 0)
uniform sampler2D LinesTex;		// a texel a line: (start.xy, delta.xy)
uniform sampler2D LightsTex;	// a texel a row: (x, y, z, radius); radius 0: no light
uniform float ShadowmapQuality;
uniform int NodesCount;

// the tree textures are 1024 texels wide
vec4 treeTexel(sampler2D tex, int index)
{
	return texelFetch(tex, ivec2(index & 1023, index >> 10), 0);
}

// Overlap test between the ray segment (centre c, half extent w, |w| = v) and an axis-aligned box (min.xy, max.xy):
// the 2D form of shadowmap.fp's separating axis test
bool overlapRayAABB(vec2 c, vec2 w, vec2 v, vec4 box)
{
	vec2 h = (box.zw - box.xy) * 0.5;
	vec2 d = c - (box.zw + box.xy) * 0.5;
	if (abs(d.x) > v.x + h.x || abs(d.y) > v.y + h.y)
		return false;
	return abs(d.x * w.y - d.y * w.x) <= h.x * v.y + h.y * v.x;
}

// Intersection of the ray with a line: the hit as a fraction of the ray, 1.0 for none
float intersectRayLine(vec2 ray_start, int line_index, vec2 raydelta, float rayd, float raydist2)
{
	const float epsilon = 0.0000001;
	vec4 line = treeTexel(LinesTex, line_index);

	vec2 raynormal = vec2(raydelta.y, -raydelta.x);

	float den = dot(raynormal, line.zw);
	if (abs(den) > epsilon)
	{
		float t_line = (rayd - dot(raynormal, line.xy)) / den;
		if (t_line >= 0.0 && t_line <= 1.0)
		{
			vec2 linehitdelta = line.xy + line.zw * t_line - ray_start;
			float t = dot(raydelta, linehitdelta) / raydist2;
			return t > 0.0 ? t : 1.0;
		}
	}
	return 1.0;
}

// The nearest hit of the ray segment with the tree's lines, as a fraction of the ray; 1.0 for none
float rayTest(vec2 ray_start, vec2 ray_end)
{
	vec2 raydelta = ray_end - ray_start;
	float raydist2 = dot(raydelta, raydelta);
	vec2 raynormal = vec2(raydelta.y, -raydelta.x);
	float rayd = dot(raynormal, ray_start);
	if (raydist2 < 1.0)
		return 1.0;

	vec2 c = (ray_start + ray_end) * 0.5;
	vec2 w = ray_end - c;
	vec2 v = abs(w);

	float t = 1.0;
	int stack[32];
	int stack_pos = 1;
	stack[0] = NodesCount - 1;
	while (stack_pos > 0)
	{
		int node_index = stack[stack_pos - 1];
		if (!overlapRayAABB(c, w, v, treeTexel(NodesTex, node_index * 2)))
		{
			stack_pos--;
			continue;
		}
		vec4 links = treeTexel(NodesTex, node_index * 2 + 1);
		int line_index = int(links.z);
		if (line_index >= 0)
		{
			t = min(intersectRayLine(ray_start, line_index, raydelta, rayd, raydist2), t);
			stack_pos--;
		}
		else if (stack_pos == 32)
		{
			stack_pos--; // stack overflow
		}
		else
		{
			stack[stack_pos - 1] = int(links.x);
			stack[stack_pos] = int(links.y);
			stack_pos++;
		}
	}
	return t;
}

void main()
{
	vec4 light = texelFetch(LightsTex, ivec2(int(gl_FragCoord.y), 0), 0);
	float radius = light.w;

	if (radius > 0.0)
	{
		// the column's ray direction: four projections around the light (see shadowmap.fp)
		vec2 raydir;
		float u = gl_FragCoord.x / ShadowmapQuality * 4.0;
		int side = int(u);
		if (side == 0) raydir = vec2(u * 2.0 - 1.0, 1.0);
		else if (side == 1) raydir = vec2(1.0, 1.0 - (u - 1.0) * 2.0);
		else if (side == 2) raydir = vec2(1.0 - (u - 2.0) * 2.0, -1.0);
		else raydir = vec2(-1.0, (u - 3.0) * 2.0 - 1.0);

		vec2 pixelpos = light.xy + raydir * radius;
		float t = rayTest(light.xy, pixelpos);
		vec2 delta = (pixelpos - light.xy) * t;
		// the hit's distance in a half float: a 1024th longer, the step it may be cut down by, so that a wall is never
		// nearer in it than it is and shadows itself
		FragColor = vec4(length(delta) * (1.0 + 1.0 / 1024.0), 0.0, 0.0, 1.0);
	}
	else
	{
		FragColor = vec4(1.0, 0.0, 0.0, 1.0);
	}
}
