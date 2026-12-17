/*
** gles_samplers.h
**
** Texture sampler handling
**
**---------------------------------------------------------------------------
**
** Copyright 2015-2019 Christoph Oelckers
** Copyright 2017-2025 GZDoom Maintainers and Contributors
** Copyright 2025-2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
** Code written prior to 2026 is also licensed under:
**
** SPDX-License-Identifier: BSD-3-Clause
**
**---------------------------------------------------------------------------
**
*/

#ifndef __GLES_SAMPLERS_H
#define __GLES_SAMPLERS_H

#include "gles_hwtexture.h"
#include "textures.h"

namespace OpenGLESRenderer
{


class FSamplerManager
{
	void UnbindAll();

public:

	FSamplerManager();
	~FSamplerManager();

	uint8_t Bind(int texunit, int num, int lastval);
	// The state Bind(num) gives a texture, with the filter settings it reads: the texture keeps it (sampler state is the
	// texture object's here). BindCached applies it to the texture bound at texunit unless that texture has it already
	uint64_t Key(int num) const;
	void BindCached(int texunit, int num, uint64_t &textureKey);
	void SetTextureFilterMode();

};

}
#endif
