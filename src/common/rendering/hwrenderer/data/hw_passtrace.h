/*
** hw_passtrace.h
**
** gl_passtrace N: the render passes a tile based GPU runs for the GL calls of a frame, on the phone and with any
** driver. While it is on, the OpenGL ES renderers hand their GL entry points to the tracer, which counts what each
** pass loads into the tiles and stores from them: a pass begins with the first draw or clear after a frame buffer
** is bound, an attachment its frame buffer does not clear (whole, before any draw) and was not invalidated since its
** last pass is loaded; the pass ends at the next bind of another frame buffer, a blit, a copy, a read back, a flush
** or the swap. That is what a tiler's driver has to do for those calls (the same counting as the desktop stands'
** tracer); a driver may do worse, never better. Under ANGLE the line also has ANGLE's own counters of the frame
** (render passes, attachment loads, unresolves of its emulated multisampled render-to-texture).
**
** Every N frames one line in the log: the passes and loads of a frame (lowest..highest over the N frames), then the
** passes of the frame with the most loads, one line each, when there were loads, or when the frame's passes changed
** since the last report. gl_passtrace 0: the renderer's entry points are its own again, nothing is counted.
**
*/

#pragma once

namespace PassTrace
{
	typedef void *(*GetProc)(const char *name);

	// gl_passtrace asks for it / the renderer's entry points are hooked
	bool Wanted();
	bool Installed();

	// Before the renderer offers its entry points: the driver's own functions the tracer reads with.
	void Begin(GetProc getProc);
	// One of the renderer's entry points (the pointer variable its loader filled): from now on the tracer's, which
	// counts and calls the driver's. A name the tracer does not count is left alone.
	void Hook(const char *name, void **slot);
	// the entry points of gl_load, which both OpenGL ES renderers call through (then each its own extension pointers)
	void HookLoader();
	// every hooked pointer back to the driver's function
	void Unhook();
	// the caller of the next copy or blit (a literal), named in the frame's listing beside it: nothing when off
	void Mark(const char *who);
	// right before each swap while installed: the frame's last pass ends, every gl_passtrace frames the report
	void EndFrame();
}
