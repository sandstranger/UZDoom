/*
** hw_dynlightdata.h
**
**
**
**---------------------------------------------------------------------------
**
** Copyright 2005-2016 Christoph Oelckers
** Copyright 2017-2025 GZDoom Maintainers and Contributors
** Copyright 2025-2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
*/

#ifndef __GLC_DYNLIGHT_H
#define __GLC_DYNLIGHT_H

#include <algorithm>
#include <math.h>
#include <string.h>

#include "tarray.h"
#include "vectors.h"

// The rectangle around a surface (a wall's, a flat's section): a corner, the unit directions along its sides (x, height, y)
// and their lengths. slope: the surface is not in it, but above and below it.
struct FLightArea
{
	FVector3 origin, du, dv;
	float ulen = 0.f, vlen = 0.f;
	bool slope = false;
};

struct FDynLightData
{
	TArray<float> arrays[3];
	FLightArea area;			// (ulen 0: none, no light grid)

	void Clear()
	{
		arrays[0].Clear();
		arrays[1].Clear();
		arrays[2].Clear();
		area.ulen = area.vlen = 0.f;
	}

	//==========================================================================
	//
	// The light grid
	//
	// A pixel's shader goes through all lights of its surface, and one floor may have dozens of small ones, of which each
	// of its pixels is in reach of one or two. With many lights on the list the surface's rectangle is cut into 8 x 8
	// cells, and after the lights follow: two vectors that turn a position into its cell (across and along), then for
	// every cell a bit a light that reaches it, 16 to a float (whole numbers: exact in any buffer, uniform or not). The
	// shader goes through the bits of its cell (main.fp, lightGridCell), in the lights' order: the same sum.
	//
	// grid: what UploadLights appends (empty when it would not pay). lights: the vec4s of the three arrays used.
	//
	//==========================================================================
	enum { GridCells = 8, GridBits = 16, GridMinLights = 8, GridMaxLights = 128 };

	// the floats a cell has for that many lights: a vec4 holds one or more cells, or a cell one or more vec4s
	static int GridWords(int lights) { return lights <= 32 ? 2 : lights <= 64 ? 4 : 8; }
	static int GridVectors(int lights) { return 2 + GridCells * GridCells * GridWords(lights) / 4; }

	void BuildGrid(const int size[3], TArray<float> &grid) const
	{
		grid.Clear();
		const int lights = (size[0] + size[1] + size[2]) / 4;
		if (area.ulen < 1.f || area.vlen < 1.f || lights < GridMinLights || lights > GridMaxLights) return;

		const int words = GridWords(lights);
		grid.Resize(GridVectors(lights) * 4);
		memset(grid.Data(), 0, grid.Size() * sizeof(float));

		const FVector3 normal = area.du ^ area.dv;
		const float cu = area.ulen / GridCells, cv = area.vlen / GridCells;
		const float margin = 1.f;	// (the shader's position is interpolated: it may take the cell next to the one it is in)
		int reached = 0, n = 0;
		for (int list = 0; list < 3; list++)
		{
			const float *light = arrays[list].Data();
			for (int i = 0; i < size[list] / 4; i++, n++, light += 16)
			{
				const FVector3 rel = FVector3(light[0], light[1], light[2]) - area.origin;
				const float u = rel | area.du, v = rel | area.dv;
				const float dist = area.slope ? 0.f : rel | normal, radius = light[3] + margin;
				const float reach2 = radius * radius - dist * dist;
				if (reach2 <= 0.f) continue;
				const float reach = sqrtf(reach2);
				const int u0 = std::max(int(floorf((u - reach) / cu)), 0), u1 = std::min(int(floorf((u + reach) / cu)), GridCells - 1);
				const int v0 = std::max(int(floorf((v - reach) / cv)), 0), v1 = std::min(int(floorf((v + reach) / cv)), GridCells - 1);
				for (int y = v0; y <= v1; y++)
				{
					const float outv = std::max(std::max(y * cv - v, v - (y + 1) * cv), 0.f);
					for (int x = u0; x <= u1; x++)
					{
						const float outu = std::max(std::max(x * cu - u, u - (x + 1) * cu), 0.f);
						if (outu * outu + outv * outv > reach2) continue;
						grid[8 + (y * GridCells + x) * words + n / GridBits] += float(1 << (n % GridBits));
						reached++;
					}
				}
			}
		}
		// most lights in most cells: the plain loop is cheaper
		if (reached * 10 > lights * GridCells * GridCells * 6)
		{
			grid.Clear();
			return;
		}
		const FVector3 rows[2] = { area.du / cu, area.dv / cv };
		for (int i = 0; i < 2; i++)
		{
			grid[i * 4] = rows[i].X;
			grid[i * 4 + 1] = rows[i].Y;
			grid[i * 4 + 2] = rows[i].Z;
			grid[i * 4 + 3] = -(rows[i] | area.origin);
		}
	}

	void Combine(int *siz, int max)
	{
		siz[0] = arrays[0].Size();
		siz[1] = siz[0] + arrays[1].Size();
		siz[2] = siz[1] + arrays[2].Size();
		arrays[0].Resize(arrays[0].Size() + arrays[1].Size() + arrays[2].Size());
		memcpy(&arrays[0][siz[0]], &arrays[1][0], arrays[1].Size() * sizeof(float));
		memcpy(&arrays[0][siz[1]], &arrays[2][0], arrays[2].Size() * sizeof(float));
		siz[0]>>=2;
		siz[1]>>=2;
		siz[2]>>=2;
		if (siz[0] > max) siz[0] = max;
		if (siz[1] > max) siz[1] = max;
		if (siz[2] > max) siz[2] = max;
	}


};

extern thread_local FDynLightData lightdata;


#endif
