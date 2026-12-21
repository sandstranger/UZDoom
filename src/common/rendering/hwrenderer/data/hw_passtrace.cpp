/*
** hw_passtrace.cpp
**
** gl_passtrace: the render passes a tile based GPU runs for a frame's GL calls (see hw_passtrace.h)
**
*/

#include <stdint.h>
#include <string.h>
#include <string>
#include <unordered_map>
#include <vector>
#include "gl_load/gl_load.h"
#include "c_cvars.h"
#include "printf.h"
#include "zstring.h"
#include "hw_passtrace.h"

// frames between two reports, 0: off
CVAR(Int, gl_passtrace, 0, 0)

#if defined(_WIN32) && !defined(_WIN64)
#define PT_API __stdcall
#else
#define PT_API
#endif

namespace
{
	typedef unsigned int GLenumT;
	typedef unsigned int GLuintT;
	typedef int GLintT;
	typedef unsigned char GLbooleanT;

	enum { C0, C1, C2, DS, NumAtt };
	const char *const AttName[NumAtt] = { "c0", "c1", "c2", "ds" };

	struct Attachment
	{
		bool present = false;
		bool invalid = false;	// invalidated (or never drawn) since its last pass: the next one need not load it
	};
	struct FrameBuffer
	{
		Attachment att[NumAtt];
	};

	PassTrace::GetProc getProc;
	bool installed;
	std::unordered_map<GLuintT, FrameBuffer> frameBuffers;
	GLuintT drawFB, readFB;
	int viewportW, viewportH;
	bool scissorOn;
	int scissorX, scissorY, scissorW = 1 << 30, scissorH = 1 << 30;
	bool depthMask = true, colorMask = true;

	struct Pass
	{
		bool live = false;
		GLuintT fb = 0;
		int w = 0, h = 0, draws = 0;
		bool touched = false;
		bool load[NumAtt] = {}, store[NumAtt] = {};
	} pass;

	// the frame
	std::string frameText;
	int framePasses, frameLoads, frameColorLoads, frameDepthLoads;
	double frameLoadMB, frameStoreMB;

	// the frames since the last report
	struct Window
	{
		int frames = 0;
		int minPasses = 0, maxPasses = 0, minLoads = 0, maxLoads = 0, maxColorLoads = 0, maxDepthLoads = 0;
		double loadMB = 0, storeMB = 0;
		std::string worstText;	// the passes of the frame with the most loads
		int worstLoads = -1;
		std::string lastText;
		std::string mostText;	// the passes of the first frame with the most passes
		int mostPasses = -1;
	} window;
	int lastReportedPasses = -1;

	void (PT_API *getAttachmentParameter)(GLenumT, GLenumT, GLenumT, GLintT *);

	FrameBuffer &Lookup(GLuintT fb)
	{
		auto it = frameBuffers.find(fb);
		if (it != frameBuffers.end()) return it->second;
		FrameBuffer &entry = frameBuffers[fb];
		if (fb == 0)
		{
			// the window: color and depth/stencil, nothing of it kept from the last frame
			entry.att[C0].present = entry.att[DS].present = true;
			entry.att[C0].invalid = entry.att[DS].invalid = true;
		}
		else if (getAttachmentParameter && fb == drawFB)
		{
			// made before the tracer started: what is attached, asked once (it is bound now)
			static const GLenumT points[NumAtt] = { 0x8CE0, 0x8CE1, 0x8CE2, 0x8D00 /* depth */ };
			for (int i = 0; i < NumAtt; i++)
			{
				GLintT type = 0;
				getAttachmentParameter(0x8CA9 /* GL_DRAW_FRAMEBUFFER */, points[i], 0x8CD0 /* OBJECT_TYPE */, &type);
				if (i == DS && type == 0) getAttachmentParameter(0x8CA9, 0x8D20 /* stencil */, 0x8CD0, &type);
				entry.att[i].present = type != 0;
			}
		}
		return entry;
	}

	// PassTrace::Mark: who the next copy or blit is, listed after the pass it ended
	const char *mark;
	void NoteMark(const char *what)
	{
		if (!mark) return;
		frameText += "  ";
		frameText += what;
		frameText += " by ";
		frameText += mark;
		frameText += "\n";
		mark = nullptr;
	}

	void EndPass(const char *why)
	{
		if (!pass.live) return;
		pass.live = false;
		if (!pass.draws && !pass.touched) return;
		FrameBuffer &fb = Lookup(pass.fb);
		const double mb = double(pass.w) * pass.h * 4 / 1e6;	// (4 bytes a pixel assumed)
		char line[256];
		int n = snprintf(line, sizeof(line), "  fbo %u %dx%d draws %d", pass.fb, pass.w, pass.h, pass.draws);
		for (int i = 0; i < NumAtt; i++)
		{
			if (!fb.att[i].present) continue;
			if (pass.load[i])
			{
				n += snprintf(line + n, sizeof(line) - n, " LOAD-%s", AttName[i]);
				frameLoads++;
				(i == DS ? frameDepthLoads : frameColorLoads)++;
				frameLoadMB += mb;
			}
			if (pass.store[i])
			{
				n += snprintf(line + n, sizeof(line) - n, " store-%s", AttName[i]);
				frameStoreMB += mb;
			}
		}
		snprintf(line + n, sizeof(line) - n, " (%s)\n", why);
		frameText += line;
		framePasses++;
	}

	void BeginPass()
	{
		if (pass.live) return;
		pass = Pass();
		pass.live = true;
		pass.fb = drawFB;
		pass.w = viewportW;
		pass.h = viewportH;
		FrameBuffer &fb = Lookup(drawFB);
		for (int i = 0; i < NumAtt; i++)
		{
			pass.load[i] = fb.att[i].present && !fb.att[i].invalid;
			pass.store[i] = fb.att[i].present;
			fb.att[i].invalid = false;
		}
	}

	void Draw()
	{
		BeginPass();
		if (!pass.draws && !pass.touched)
		{
			pass.w = viewportW;
			pass.h = viewportH;
		}
		else
		{
			if (viewportW > pass.w) pass.w = viewportW;
			if (viewportH > pass.h) pass.h = viewportH;
		}
		pass.draws++;
	}

	bool FullScissor()
	{
		return !scissorOn || (scissorX <= 0 && scissorY <= 0 && scissorX + scissorW >= viewportW && scissorY + scissorH >= viewportH);
	}

	void Invalidate(GLenumT target, int count, const GLenumT *attachments)
	{
		const GLuintT id = target == 0x8CA8 /* GL_READ_FRAMEBUFFER */ ? readFB : drawFB;
		FrameBuffer &fb = Lookup(id);
		const bool drawn = pass.live && pass.fb == id && (pass.draws || pass.touched);
		for (int i = 0; i < count; i++)
		{
			const GLenumT a = attachments[i];
			int k = -1;
			if (a == 0x8D00 || a == 0x8D20 || a == 0x821A || a == 0x1801 || a == 0x1802) k = DS;	// depth, stencil, both
			else if (a == 0x1800) k = C0;	// the window's color
			else if (a >= 0x8CE0 && a <= 0x8CE2) k = int(a - 0x8CE0);
			if (k < 0) continue;
			fb.att[k].invalid = true;
			if (drawn) pass.store[k] = false;
			else if (pass.live && pass.fb == id) pass.load[k] = false;
		}
	}

	void Attach(GLenumT target, GLenumT attachment)
	{
		const GLuintT id = target == 0x8CA8 ? readFB : drawFB;
		if (pass.live && pass.fb == id) EndPass("attach");
		FrameBuffer &fb = Lookup(id);
		for (int k = 0; k < NumAtt; k++)
		{
			if ((k == DS && (attachment == 0x8D00 || attachment == 0x8D20 || attachment == 0x821A)) || (k < DS && attachment == 0x8CE0u + k))
			{
				fb.att[k].present = true;
				fb.att[k].invalid = false;
			}
		}
	}

	//==========================================================================
	//
	// ANGLE's counters of the frame (GL_AMD_performance_monitor)
	//
	//==========================================================================

	struct AngleCounter
	{
		const char *name;
		bool perFrame;	// ANGLE resets it at every present, the others keep growing
		int index = -1;
		uint64_t last = 0;
		bool haveLast = false;
		uint64_t sum = 0, max = 0;
	};
	AngleCounter angleCounters[] = {
		{ "renderPasses", true }, { "colorLoadOpLoads", false }, { "depthLoadOpLoads", false }, { "stencilLoadOpLoads", false },
		{ "colorAttachmentUnresolves", false }, { "depthAttachmentUnresolves", false }, { "stencilAttachmentUnresolves", false },
		{ "colorStoreOpStores", false }, { "depthStoreOpStores", false } };
	bool angle;
	void (PT_API *perfData)(GLuintT, GLenumT, int, GLuintT *, GLintT *);
	std::vector<uint8_t> perfResults;

	void InitAngle()
	{
		angle = false;
		auto getString = (const GLbooleanT *(PT_API *)(GLenumT))getProc("glGetString");
		const char *renderer = getString ? (const char *)getString(0x1F01 /* GL_RENDERER */) : nullptr;
		if (!renderer || !strstr(renderer, "ANGLE")) return;
		auto counters = (void (PT_API *)(GLuintT, GLintT *, GLintT *, int, GLuintT *))getProc("glGetPerfMonitorCountersAMD");
		auto counterString = (void (PT_API *)(GLuintT, GLuintT, int, int *, char *))getProc("glGetPerfMonitorCounterStringAMD");
		auto begin = (void (PT_API *)(GLuintT))getProc("glBeginPerfMonitorAMD");
		auto getError = (GLenumT (PT_API *)())getProc("glGetError");
		perfData = (void (PT_API *)(GLuintT, GLenumT, int, GLuintT *, GLintT *))getProc("glGetPerfMonitorCounterDataAMD");
		if (!counters || !counterString || !begin || !perfData) return;
		// ANGLE: one group ("vulkan"), monitor 0 only; it keeps the counters up to date while a monitor is begun
		GLintT num = 0, maxActive = 0;
		counters(0, &num, &maxActive, 0, nullptr);
		if (num <= 0 || num > 1024) return;
		std::vector<GLuintT> ids(num);
		counters(0, &num, &maxActive, num, ids.data());
		for (auto &c : angleCounters) c = AngleCounter{ c.name, c.perFrame };
		for (GLintT i = 0; i < num; i++)
		{
			char name[96] = {};
			int length = 0;
			counterString(0, ids[i], sizeof(name) - 1, &length, name);
			for (auto &c : angleCounters)
				if (!strcmp(c.name, name)) c.index = (int)ids[i];
		}
		begin(0);	// (gl_mem_report may have begun it: an error then)
		if (getError) while (getError() != 0) {}
		angle = true;
	}

	void ReadAngle()
	{
		GLuintT size = 0;
		GLintT written = 0;
		perfData(0, 0x8BC5 /* GL_PERFMON_RESULT_SIZE_AMD */, sizeof(size), &size, &written);
		if (size == 0 || size > (1u << 20)) return;
		perfResults.resize(size);
		written = 0;
		perfData(0, 0x8BC6 /* GL_PERFMON_RESULT_AMD */, (int)size, (GLuintT *)perfResults.data(), &written);
		struct Triplet { uint32_t group, counter; uint64_t value; };
		const Triplet *t = (const Triplet *)perfResults.data();
		const int count = written > 0 ? int(size_t(written) / sizeof(Triplet)) : 0;
		for (int i = 0; i < count; i++)
		{
			for (auto &c : angleCounters)
			{
				if (t[i].group != 0 || c.index != (int)t[i].counter) continue;
				uint64_t frame = c.perFrame ? t[i].value : (c.haveLast ? t[i].value - c.last : 0);
				c.last = t[i].value;
				if (!c.haveLast && !c.perFrame)
				{
					c.haveLast = true;
					continue;
				}
				c.haveLast = true;
				c.sum += frame;
				if (frame > c.max) c.max = frame;
			}
		}
	}

	//==========================================================================
	//
	// The hooks: each counts, then calls the driver's function
	//
	//==========================================================================

#define PT_HOOK(ret, name, params) \
	ret (PT_API *real_##name) params = nullptr; \
	ret PT_API hook_##name params

	PT_HOOK(void, glBindFramebuffer, (GLenumT target, GLuintT fb))
	{
		if (target == 0x8D40 /* GL_FRAMEBUFFER */ || target == 0x8CA9 /* GL_DRAW_FRAMEBUFFER */)
		{
			if (fb != drawFB) EndPass("bind");
			drawFB = fb;
		}
		if (target != 0x8CA9) readFB = fb;
		real_glBindFramebuffer(target, fb);
		if (target != 0x8CA8) Lookup(fb);
	}
	PT_HOOK(void, glViewport, (GLintT x, GLintT y, int w, int h)) { viewportW = w; viewportH = h; real_glViewport(x, y, w, h); }
	PT_HOOK(void, glScissor, (GLintT x, GLintT y, int w, int h)) { scissorX = x; scissorY = y; scissorW = w; scissorH = h; real_glScissor(x, y, w, h); }
	PT_HOOK(void, glEnable, (GLenumT cap)) { if (cap == 0x0C11) scissorOn = true; real_glEnable(cap); }
	PT_HOOK(void, glDisable, (GLenumT cap)) { if (cap == 0x0C11) scissorOn = false; real_glDisable(cap); }
	PT_HOOK(void, glDepthMask, (GLbooleanT m)) { depthMask = m != 0; real_glDepthMask(m); }
	PT_HOOK(void, glColorMask, (GLbooleanT r, GLbooleanT g, GLbooleanT b, GLbooleanT a)) { colorMask = r && g && b && a; real_glColorMask(r, g, b, a); }
	PT_HOOK(void, glClear, (GLenumT mask))
	{
		BeginPass();
		if (FullScissor() && !pass.draws)
		{
			if ((mask & 0x4000) && colorMask) pass.load[C0] = pass.load[C1] = pass.load[C2] = false;
			if ((mask & 0x500) == 0x500 && depthMask) pass.load[DS] = false;	// depth and stencil: the whole attachment
		}
		pass.touched = true;
		real_glClear(mask);
	}
	PT_HOOK(void, glInvalidateFramebuffer, (GLenumT target, int n, const GLenumT *a)) { Invalidate(target, n, a); real_glInvalidateFramebuffer(target, n, a); }
	PT_HOOK(void, glDiscardFramebufferEXT, (GLenumT target, int n, const GLenumT *a)) { Invalidate(target, n, a); real_glDiscardFramebufferEXT(target, n, a); }
	PT_HOOK(void, glFramebufferTexture2D, (GLenumT t, GLenumT a, GLenumT tt, GLuintT tex, GLintT l)) { Attach(t, a); real_glFramebufferTexture2D(t, a, tt, tex, l); }
	PT_HOOK(void, glFramebufferRenderbuffer, (GLenumT t, GLenumT a, GLenumT rt, GLuintT rb)) { Attach(t, a); real_glFramebufferRenderbuffer(t, a, rt, rb); }
	PT_HOOK(void, glFramebufferTexture2DMultisampleEXT, (GLenumT t, GLenumT a, GLenumT tt, GLuintT tex, GLintT l, int s)) { Attach(t, a); real_glFramebufferTexture2DMultisampleEXT(t, a, tt, tex, l, s); }
	PT_HOOK(void, glDeleteFramebuffers, (int n, const GLuintT *fbs))
	{
		for (int i = 0; i < n; i++)
		{
			if (pass.live && pass.fb == fbs[i]) EndPass("delete");
			if (fbs[i] != 0) frameBuffers.erase(fbs[i]);
		}
		real_glDeleteFramebuffers(n, fbs);
	}
	PT_HOOK(void, glBlitFramebuffer, (GLintT a, GLintT b, GLintT c, GLintT d, GLintT e, GLintT f, GLintT g, GLintT h, GLenumT m, GLenumT q))
	{
		EndPass("BLIT");
		NoteMark("BLIT");
		char line[96];
		snprintf(line, sizeof(line), "  BLIT fbo %u -> %u\n", readFB, drawFB);
		frameText += line;
		real_glBlitFramebuffer(a, b, c, d, e, f, g, h, m, q);
	}
	PT_HOOK(void, glCopyTexSubImage2D, (GLenumT t, GLintT l, GLintT x, GLintT y, GLintT a, GLintT b, int w, int h)) { EndPass("COPYTEX"); NoteMark("COPYTEX"); real_glCopyTexSubImage2D(t, l, x, y, a, b, w, h); }
	PT_HOOK(void, glCopyTexImage2D, (GLenumT t, GLintT l, GLenumT f, GLintT x, GLintT y, int w, int h, GLintT b)) { EndPass("COPYTEX"); NoteMark("COPYTEX"); real_glCopyTexImage2D(t, l, f, x, y, w, h, b); }
	PT_HOOK(void, glCopyImageSubData, (GLuintT a, GLenumT b, GLintT c, GLintT d, GLintT e, GLintT f, GLuintT g, GLenumT h, GLintT i, GLintT j, GLintT k, GLintT l, int m, int n, int o))
	{
		EndPass("COPYIMG");
		real_glCopyImageSubData(a, b, c, d, e, f, g, h, i, j, k, l, m, n, o);
	}
	PT_HOOK(void, glFlush, ()) { EndPass("FLUSH"); real_glFlush(); }
	PT_HOOK(void, glFinish, ()) { EndPass("FINISH"); real_glFinish(); }
	PT_HOOK(void, glReadPixels, (GLintT x, GLintT y, int w, int h, GLenumT f, GLenumT t, void *p)) { EndPass("READPIXELS"); real_glReadPixels(x, y, w, h, f, t, p); }
	PT_HOOK(void, glDrawArrays, (GLenumT m, GLintT f, int n)) { Draw(); real_glDrawArrays(m, f, n); }
	PT_HOOK(void, glDrawElements, (GLenumT m, int n, GLenumT t, const void *i)) { Draw(); real_glDrawElements(m, n, t, i); }
	PT_HOOK(void, glDrawArraysInstanced, (GLenumT m, GLintT f, int n, int c)) { Draw(); real_glDrawArraysInstanced(m, f, n, c); }
	PT_HOOK(void, glDrawElementsInstanced, (GLenumT m, int n, GLenumT t, const void *i, int c)) { Draw(); real_glDrawElementsInstanced(m, n, t, i, c); }
	PT_HOOK(void, glMultiDrawArraysIndirectEXT, (GLenumT m, const void *i, int c, int s)) { Draw(); real_glMultiDrawArraysIndirectEXT(m, i, c, s); }
	PT_HOOK(void, glMultiDrawElementsIndirectEXT, (GLenumT m, GLenumT t, const void *i, int c, int s)) { Draw(); real_glMultiDrawElementsIndirectEXT(m, t, i, c, s); }

	struct HookEntry
	{
		const char *name;
		void *hook;
		void **real;
		void **slot = nullptr;
	};
#define PT_ENTRY(name) { #name, (void *)hook_##name, (void **)&real_##name }
	HookEntry hooks[] = {
		PT_ENTRY(glBindFramebuffer), PT_ENTRY(glViewport), PT_ENTRY(glScissor), PT_ENTRY(glEnable), PT_ENTRY(glDisable),
		PT_ENTRY(glDepthMask), PT_ENTRY(glColorMask), PT_ENTRY(glClear), PT_ENTRY(glInvalidateFramebuffer),
		PT_ENTRY(glDiscardFramebufferEXT), PT_ENTRY(glFramebufferTexture2D), PT_ENTRY(glFramebufferRenderbuffer),
		PT_ENTRY(glFramebufferTexture2DMultisampleEXT), PT_ENTRY(glDeleteFramebuffers), PT_ENTRY(glBlitFramebuffer),
		PT_ENTRY(glCopyTexSubImage2D), PT_ENTRY(glCopyTexImage2D), PT_ENTRY(glCopyImageSubData), PT_ENTRY(glFlush),
		PT_ENTRY(glFinish), PT_ENTRY(glReadPixels), PT_ENTRY(glDrawArrays), PT_ENTRY(glDrawElements),
		PT_ENTRY(glDrawArraysInstanced), PT_ENTRY(glDrawElementsInstanced), PT_ENTRY(glMultiDrawArraysIndirectEXT),
		PT_ENTRY(glMultiDrawElementsIndirectEXT) };

	void ResetFrame()
	{
		frameText.clear();
		framePasses = frameLoads = frameColorLoads = frameDepthLoads = 0;
		frameLoadMB = frameStoreMB = 0;
		// the window keeps nothing from the frame before
		FrameBuffer &win = Lookup(0);
		win.att[C0].invalid = win.att[DS].invalid = true;
	}

	void Report()
	{
		const Window &w = window;
		FString line;
		line.Format("Render passes (gl_passtrace, %d frames): %d..%d passes a frame, %d..%d LOAD a frame (color %d, depth/stencil %d at most), "
			"%.1f MB loaded, %.1f MB stored a frame (4 bytes a pixel)", w.frames, w.minPasses, w.maxPasses, w.minLoads, w.maxLoads,
			w.maxColorLoads, w.maxDepthLoads, w.loadMB / w.frames, w.storeMB / w.frames);
		if (angle)
		{
			line += " | ANGLE a frame (mean, highest):";
			bool first = true;
			for (auto &c : angleCounters)
			{
				if (c.index < 0) continue;
				line.AppendFormat("%s %s %.1f %llu", first ? "" : ",", c.name, double(c.sum) / w.frames, (unsigned long long)c.max);
				first = false;
				c.sum = c.max = 0;
			}
		}
		Printf("%s\n", line.GetChars());
		if (w.maxLoads > 0)
			Printf("the passes of the frame with the most LOADs:\n%s", w.worstText.c_str());
		else if (w.maxPasses != w.minPasses)	// what the frames with a pass more than the others draw
			Printf("the passes of the frame with the most passes (%d, others %d):\n%s", w.maxPasses, w.minPasses, w.mostText.c_str());
		else if (w.maxPasses != lastReportedPasses)
			Printf("the passes of a frame:\n%s", w.lastText.c_str());
		lastReportedPasses = w.maxPasses;
	}
}

namespace PassTrace
{
	bool Wanted() { return gl_passtrace > 0; }
	bool Installed() { return installed; }
	void Mark(const char *who) { if (installed) mark = who; }

	void Begin(GetProc proc)
	{
		getProc = proc;
		frameBuffers.clear();
		pass = Pass();
		drawFB = readFB = 0;
		viewportW = viewportH = 0;
		scissorOn = false;
		depthMask = colorMask = true;
		window = Window();
		lastReportedPasses = -1;
		getAttachmentParameter = (void (PT_API *)(GLenumT, GLenumT, GLenumT, GLintT *))getProc("glGetFramebufferAttachmentParameteriv");
		InitAngle();
		ResetFrame();
		installed = true;
	}

	void Hook(const char *name, void **slot)
	{
		if (!slot || !*slot) return;
		for (auto &h : hooks)
		{
			if (strcmp(h.name, name) != 0 || h.slot) continue;
			*h.real = *slot;
			*slot = h.hook;
			h.slot = slot;
			return;
		}
	}

	void HookLoader()
	{
#define PT_LOADER(name) Hook(#name, (void **)&_ptrc_##name)
		PT_LOADER(glBindFramebuffer); PT_LOADER(glViewport); PT_LOADER(glScissor); PT_LOADER(glEnable); PT_LOADER(glDisable);
		PT_LOADER(glDepthMask); PT_LOADER(glColorMask); PT_LOADER(glClear); PT_LOADER(glInvalidateFramebuffer);
		PT_LOADER(glFramebufferTexture2D); PT_LOADER(glFramebufferRenderbuffer); PT_LOADER(glDeleteFramebuffers);
		PT_LOADER(glBlitFramebuffer); PT_LOADER(glCopyTexSubImage2D); PT_LOADER(glCopyTexImage2D); PT_LOADER(glCopyImageSubData);
		PT_LOADER(glFlush); PT_LOADER(glFinish); PT_LOADER(glReadPixels); PT_LOADER(glDrawArrays); PT_LOADER(glDrawElements);
		PT_LOADER(glDrawArraysInstanced); PT_LOADER(glDrawElementsInstanced);
#undef PT_LOADER
	}

	void Unhook()
	{
		for (auto &h : hooks)
		{
			if (!h.slot) continue;
			if (*h.slot == h.hook) *h.slot = *h.real;
			h.slot = nullptr;
		}
		installed = false;
	}

	void EndFrame()
	{
		EndPass("swap");
		if (angle) ReadAngle();
		Window &w = window;
		if (w.frames == 0)
		{
			w.minPasses = w.maxPasses = framePasses;
			w.minLoads = w.maxLoads = frameLoads;
		}
		w.frames++;
		if (framePasses < w.minPasses) w.minPasses = framePasses;
		if (framePasses > w.maxPasses) w.maxPasses = framePasses;
		if (frameLoads < w.minLoads) w.minLoads = frameLoads;
		if (frameLoads > w.maxLoads) w.maxLoads = frameLoads;
		if (frameColorLoads > w.maxColorLoads) w.maxColorLoads = frameColorLoads;
		if (frameDepthLoads > w.maxDepthLoads) w.maxDepthLoads = frameDepthLoads;
		w.loadMB += frameLoadMB;
		w.storeMB += frameStoreMB;
		if (frameLoads > w.worstLoads)
		{
			w.worstLoads = frameLoads;
			w.worstText = frameText;
		}
		w.lastText = frameText;
		if (framePasses > w.mostPasses)
		{
			w.mostPasses = framePasses;
			w.mostText = frameText;
		}
		if (w.frames >= gl_passtrace)
		{
			Report();
			w = Window();
		}
		ResetFrame();
	}
}
