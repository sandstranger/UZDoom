/*
** jit_arm32.cpp
**
** ZScript JIT for 32-bit ARM (armeabi-v7a): ARM state (A32) code, never Thumb, generated with sljit
** (libraries/sljit, configured in sljitConfigPre.h). asmjit, which the x86-64 and arm64 JITs use, has no AArch32
** backend.
**
**---------------------------------------------------------------------------
**
** Copyright 2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
** How it works:
**
** A compiled function runs on an ordinary VM frame: the VM registers stay in the frame, at offsets from the frame
** that are constants of the function, so JIT code and the interpreter share their conventions (PARAM / CALL /
** RESULT, the frame's string registers and extra space). A function without strings, special inits and extra space
** keeps its frame on the native stack, set up by its own prologue, as the x86-64 and arm64 JITs do; the others get
** one from the interpreter's frame stack (AllocFrame + VMFillParams), popped on every way out.
**
** The frequent instructions are compiled: constants and moves, the loads and stores (with their null checks),
** integer, float and vector arithmetic, comparisons and jumps, PARAM, VTBL, CALL / CALL_K and RET. Every other
** instruction runs through the interpreter's own code, one instruction at a time (JitArm32Step, vmexec.cpp: the
** interpreter compiled once more with NEXTOP returning), on the JIT function's frame. That includes the string
** instructions and the rare paths of compiled instructions (a null pointer, an index out of bounds: the
** interpreter's code then throws the exception it would throw anyway). A branch the JIT leaves to the interpreter
** tells where it went through f->PC.
**
** Calls: a native function with a direct entry (DirectNativeCall) is called straight from JIT code, its arguments
** laid out by the AAPCS rules armeabi-v7a uses (softfp: a double in an even pair of core registers or in an 8 byte
** aligned stack slot) in a block of the JIT frame's locals, which one of a few C++ wrappers passes on; the first
** result comes back in registers, the others through pointers after the arguments, like the arm64 JIT does it. A
** script function that is compiled is called directly (VMScriptFunction::JitArm32Code, int code(VMValue *params,
** VMReturn *ret, int numret)), with the VMReturns of its RESULTs in the caller's locals. Every other call (natives
** without a direct entry, argument lists the layout does not take, functions not compiled yet or left to the
** interpreter) goes through VMFunction::JitCall (JitArm32CallVM).
**
** As in the arm64 JIT, C++ exceptions never unwind through JIT frames (an unwinder cannot step over JIT code:
** ARM EHABI has no way to register it): everything JIT code calls catches them, keeps them aside and returns -1,
** JIT code then returns -1 as well. VMFunction::JitCall of a compiled function is JitArm32Entry; its ScriptCall is
** JitScriptCall, which rethrows for C++ callers. On its error exit a compiled function adds its name and the line of
** the failed instruction (f->PC) to a VM abort's stack trace, like the interpreter's handler does.
*/

#include <algorithm>
#include <exception>
#include <vector>
#include <cstring>
#include <cmath>
#include <sys/mman.h>
#include "jit.h"
#include "vmintern.h"
#include "types.h"
#include "stats.h"
#include "printf.h"
#include "cmdlib.h"
#include "dobject.h"
#include "memstats.h"
#include "sljitLir.h"

extern cycle_t VMCycles[10];
extern int VMCalls[10];

// vmexec.cpp: the interpreter, one instruction at a time, and SetReturn
int JitArm32Step(VMFrame *f, const VMOP *pc, VMReturn *ret, int numret);
int JitArm32CallVM(VMFrame *f, const VMOP *pc, VMFunction *call);
void JitArm32SetReturn(VMFrame *f, VMReturn *ret, int regtype, int regnum);

#if defined(__ARM_PCS_VFP)
#error "jit_arm32 passes doubles to natives in core registers (softfp, armeabi-v7a)"
#endif

static_assert(sizeof(void *) == 4, "jit_arm32 is the JIT for 32-bit ARM");
static_assert(sizeof(VMValue) == 8, "PARAM writes 8 byte parameter slots");
static_assert(sizeof(VMReturn) == 8, "RET indexes 8 byte return slots");
static_assert(OF_EuthanizeMe == (1 << 5), "the read barrier tests bit 5");

/////////////////////////////////////////////////////////////////////////////
// Exceptions caught on their way into JIT code

static thread_local std::exception_ptr JitPendingException;

// Only call this from a catch block
void JitStashException()
{
	JitPendingException = std::current_exception();
}

[[noreturn]] static void JitRethrowPendingException()
{
	std::exception_ptr e = std::move(JitPendingException);
	JitPendingException = nullptr;
	if (!e)
		I_Error("JIT code reported an error without an exception");
	std::rethrow_exception(e);
}

int JitCallNoThrow(VMFunction *func, VMValue *params, int numparams, VMReturn *ret, int numret)
{
	try
	{
		return func->ScriptCall(func, params, numparams, ret, numret);
	}
	catch (...)
	{
		JitStashException();
		return -1;
	}
}

int JitScriptCall(VMFunction *func, VMValue *params, int numparams, VMReturn *ret, int numret)
{
	int result = func->JitCall(func, params, numparams, ret, numret);
	if (result < 0)
		JitRethrowPendingException();
	return result;
}

// The line of the failed instruction, as the interpreter's handler adds it (VM aborts only)
static void AnnotatePendingException(VMScriptFunction *sfunc, const VMOP *pc)
{
	if (!JitPendingException)
		return;
	try
	{
		std::rethrow_exception(JitPendingException);
	}
	catch (CVMAbortException &err)
	{
		err.MaybePrintMessage();
		const bool inside = pc >= sfunc->Code && pc < sfunc->Code + sfunc->CodeSize;
		err.stacktrace.AppendFormat("Called from %s at %s, line %d\n", sfunc->PrintableName, sfunc->SourceFileName.GetChars(),
			inside ? sfunc->PCToLine(pc) : -1);
	}
	catch (...)
	{
	}
}

// Raised by JIT code itself (IJMP out of its table)
static int JitArm32Throw(VMFrame *f, const VMOP *pc, int reason)
{
	f->PC = pc;
	try
	{
		ThrowAbortException(EVMAbortException(reason), nullptr);
	}
	catch (...)
	{
		JitStashException();
	}
	return -1;
}

// Casts where the x86-64 and arm64 JITs differ from the interpreter (mods are tested with those): F2U through 64 bits,
// V42S (which the interpreter does not have)
static int JitArm32CastF2U(const double *b)
{
	return (int)(uint32_t)(int64_t)*b;
}

static void JitArm32CastV42S(FString *a, const double *b)
{
	a->Format("(%.5f, %.5f, %.5f, %.5f)", b[0], b[1], b[2], b[3]);
}

/////////////////////////////////////////////////////////////////////////////
// Direct native calls (VMNativeFunction::DirectNativeCall)
//
// JIT code lays the arguments out the way AAPCS (armeabi-v7a: softfp) passes them - 32-bit words in r0-r3, then on
// the stack; a double in an even register pair or an 8 byte aligned stack slot, never split - and one of these
// wrappers calls the target with 4 register words (+ the stack words when it needs them). A function only reads the
// words its own parameters use; an int, pointer or double result comes back in r0 (r0:r1). The try/catch keeps
// exceptions out of the JIT frame.

enum { JitNativeStackWords = 48, JitNativeFewStackWords = 8 };

struct JitArm32NativeArgs
{
	VMNativeFunction *func;
	void *target;
	uint32_t w[4 + JitNativeStackWords];
	uint32_t ret[2];
};

typedef uint64_t (*JitNativeFunc4)(uint32_t, uint32_t, uint32_t, uint32_t);
typedef uint64_t (*JitNativeFuncFew)(uint32_t, uint32_t, uint32_t, uint32_t,
	uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
typedef uint64_t (*JitNativeFuncStack)(uint32_t, uint32_t, uint32_t, uint32_t,
	uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
	uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
	uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
	uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
static_assert(JitNativeStackWords == 48 && JitNativeFewStackWords == 8, "the wrappers pass 8 / 48 stack words");

static int JitArm32NativeFailed(JitArm32NativeArgs *a)
{
	try
	{
		throw;
	}
	catch (CVMAbortException &err)
	{
		// (as the interpreter's CALL)
		err.MaybePrintMessage();
		err.stacktrace.AppendFormat("Called from %s\n", a->func->PrintableName);
		JitStashException();
	}
	catch (...)
	{
		JitStashException();
	}
	return -1;
}

static int JitArm32CallNative4(JitArm32NativeArgs *a)
{
	try
	{
		const uint64_t r = reinterpret_cast<JitNativeFunc4>(a->target)(a->w[0], a->w[1], a->w[2], a->w[3]);
		a->ret[0] = (uint32_t)r;
		a->ret[1] = (uint32_t)(r >> 32);
		return 0;
	}
	catch (...)
	{
		return JitArm32NativeFailed(a);
	}
}

static int JitArm32CallNativeFew(JitArm32NativeArgs *a)
{
	try
	{
		const uint32_t *w = a->w;
		const uint64_t r = reinterpret_cast<JitNativeFuncFew>(a->target)(w[0], w[1], w[2], w[3],
			w[4], w[5], w[6], w[7], w[8], w[9], w[10], w[11]);
		a->ret[0] = (uint32_t)r;
		a->ret[1] = (uint32_t)(r >> 32);
		return 0;
	}
	catch (...)
	{
		return JitArm32NativeFailed(a);
	}
}

static int JitArm32CallNativeStack(JitArm32NativeArgs *a)
{
	try
	{
		const uint32_t *w = a->w;
		const uint64_t r = reinterpret_cast<JitNativeFuncStack>(a->target)(w[0], w[1], w[2], w[3],
			w[4], w[5], w[6], w[7], w[8], w[9], w[10], w[11], w[12], w[13], w[14], w[15],
			w[16], w[17], w[18], w[19], w[20], w[21], w[22], w[23], w[24], w[25], w[26], w[27],
			w[28], w[29], w[30], w[31], w[32], w[33], w[34], w[35], w[36], w[37], w[38], w[39],
			w[40], w[41], w[42], w[43], w[44], w[45], w[46], w[47], w[48], w[49], w[50], w[51]);
		a->ret[0] = (uint32_t)r;
		a->ret[1] = (uint32_t)(r >> 32);
		return 0;
	}
	catch (...)
	{
		return JitArm32NativeFailed(a);
	}
}

/////////////////////////////////////////////////////////////////////////////
// The entry of a compiled function
//
// Compiled code is int code(VMValue *params, VMReturn *ret, int numret) (sljit takes at most 4 arguments, JitCall has
// 5: the function is a constant of its code, numparams is always its NumArgs, as VMFillParams asserts). JIT code
// calls it directly (VMScriptFunction::JitArm32Code); C++ and the interpreter through JitCall = JitArm32Entry.
//
// A function without string registers, special inits and extra space keeps its VM frame on the native stack, in its
// own locals, as the x86-64 and arm64 JITs do: its prologue writes the frame's header (what JitArm32Step and the
// stack trace need), its arguments and zeroes for the other registers. Every other function gets an interpreter frame
// (JitArm32AllocFrame: AllocFrame + VMFillParams) and pops it on every way out.

typedef int (*JitArm32Code)(VMValue *params, VMReturn *ret, int numret);

static int JitArm32Entry(VMFunction *func, VMValue *params, int numparams, VMReturn *ret, int numret)
{
	return reinterpret_cast<JitArm32Code>(static_cast<VMScriptFunction *>(func)->JitArm32Code)(params, ret, numret);
}

static VMFrame *JitArm32AllocFrame(VMScriptFunction *sfunc, VMValue *params)
{
	VMFrameStack *stack = &GlobalVMStack;
	VMFrame *f = nullptr;
	try
	{
		VMCalls[0]++;
		f = stack->AllocFrame(sfunc);
		VMFillParams(params, f, sfunc->NumArgs);
		f->PC = nullptr;
		return f;
	}
	catch (...)
	{
		if (f != nullptr)
			stack->PopFrame();
		JitStashException();
		return nullptr;
	}
}

static void JitArm32PopFrame()
{
	GlobalVMStack.PopFrame();
}

// On the error exit: the function and line of the failed instruction (f->PC) for a VM abort's stack trace
static void JitArm32Failed(VMFrame *f)
{
	AnnotatePendingException(static_cast<VMScriptFunction *>(f->Func), f->PC);
}

/////////////////////////////////////////////////////////////////////////////
// Code memory: RWX blocks, or blocks switched between RW and RX where execmem is not allowed (sljit's
// SLJIT_MALLOC_EXEC and SLJIT_UPDATE_WX_FLAGS, sljitConfigPre.h)

static TArray<uint8_t *> JitBlocks;
static TArray<size_t> JitBlockSizes;
static size_t JitBlockPos = 0;
static size_t JitBlockSize = 0;
static bool JitWriteXorExecute = false;

static int FindJitBlock(const void *p)
{
	for (int i = (int)JitBlocks.Size() - 1; i >= 0; i--)
	{
		if ((const uint8_t *)p >= JitBlocks[i] && (const uint8_t *)p < JitBlocks[i] + JitBlockSizes[i])
			return i;
	}
	return -1;
}

extern "C" void *UZDoomSljitMallocExec(unsigned long size)
{
	size = (size + 15) & ~15ul;
	if (JitBlocks.Size() > 0 && JitBlockPos + size <= JitBlockSize)
	{
		uint8_t *p = JitBlocks.Last() + JitBlockPos;
		JitBlockPos += size;
		if (JitWriteXorExecute)
			mprotect(JitBlocks.Last(), JitBlockSizes.Last(), PROT_READ | PROT_WRITE);
		return p;
	}

	const size_t bytes = std::max<size_t>(1024 * 1024, (size + 0xffff) & ~size_t(0xffff));
	void *p = MAP_FAILED;
	if (!JitWriteXorExecute)
	{
		p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (p == MAP_FAILED)
			JitWriteXorExecute = true;	// (SELinux execmem: write, then switch to RX)
	}
	if (JitWriteXorExecute)
		p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED)
		return nullptr;

	JitBlocks.Push((uint8_t *)p);
	JitBlockSizes.Push(bytes);
	JitBlockSize = bytes;
	JitBlockPos = size;
	StatJitBytes.fetch_add((int64_t)bytes, std::memory_order_relaxed);
	return p;
}

extern "C" void UZDoomSljitUpdateWXFlags(void *from, void *to, int enable_exec)
{
	if (!JitWriteXorExecute)
		return;
	int block = FindJitBlock(from);
	if (block >= 0)
		mprotect(JitBlocks[block], JitBlockSizes[block], enable_exec ? (PROT_READ | PROT_EXEC) : (PROT_READ | PROT_WRITE));
}

void JitRelease()
{
	for (unsigned i = 0; i < JitBlocks.Size(); i++)
	{
		munmap(JitBlocks[i], JitBlockSizes[i]);
		StatJitBytes.fetch_sub((int64_t)JitBlockSizes[i], std::memory_order_relaxed);
	}
	JitBlocks.Clear();
	JitBlockSizes.Clear();
	JitBlockPos = 0;
	JitBlockSize = 0;
}

// No native stack walk on 32-bit ARM: the script frames are in the VM abort's stack trace already (see the top)
FString JitCaptureStackTrace(int framesToSkip, bool includeNativeFrames, int maxFrames)
{
	return FString();
}

/////////////////////////////////////////////////////////////////////////////
// The compiler

#define A				(pc->a)
#define B				(pc->b)
#define C				(pc->c)
#define Cs				(pc->cs)
#define BC				(pc->i16u)
#define BCs				(pc->i16)
#define ABCs			(pc->i24)
#define JMPOFS(x)		((x)->i24)

// sljit operands: (type, word) pairs
#define REG(r)			(r), 0
#define IMM(v)			SLJIT_IMM, (sljit_sw)(v)
#define MEMABS(p)		SLJIT_MEM0(), (sljit_sw)(p)
#define MEMB(r, ofs)	SLJIT_MEM1(r), (sljit_sw)(ofs)
#define REGD(i)			SLJIT_MEM1(SLJIT_S0), (sljit_sw)(offD + 4 * (int)(i))
#define REGF(i)			SLJIT_MEM1(SLJIT_S0), (sljit_sw)(offF + 8 * (int)(i))
#define REGA(i)			SLJIT_MEM1(SLJIT_S0), (sljit_sw)(offA + 4 * (int)(i))
#define KF(i)			MEMABS(&konstf[i])
#define LOCAL(ofs)		SLJIT_MEM1(SLJIT_SP), (sljit_sw)(ofs)

static const double JitEpsilon = EQUAL_EPSILON;
static const double JitNegEpsilon = -(double)EQUAL_EPSILON;
static const double JitZero = 0.0;

class JitArm32Compiler
{
public:
	JitArm32Compiler(VMScriptFunction *sfunc) : sfunc(sfunc) { }
	~JitArm32Compiler() { if (cc) sljit_free_compiler(cc); }

	void *Compile();

private:
	VMScriptFunction *sfunc;
	struct sljit_compiler *cc = nullptr;
	const VMOP *code = nullptr;
	int codeSize = 0;
	const int *konstd = nullptr;
	const double *konstf = nullptr;
	const FString *konsts = nullptr;
	const FVoidObj *konsta = nullptr;

	// the registers' offsets from the frame (S0)
	int offParam = 0, offF = 0, offS = 0, offA = 0, offD = 0, offExtra = 0;

	std::vector<struct sljit_label *> labels;			// per instruction
	struct PendingJump { struct sljit_jump *jump; int target; int from; };
	std::vector<PendingJump> pending;					// to instructions, set when all labels exist
	std::vector<struct sljit_jump *> errorJumps;		// to the error exit (return -1)
	struct SlowPath { std::vector<struct sljit_jump *> from; int op; int resume; int throwReason; };
	std::vector<SlowPath> slowPaths;					// the interpreter runs the instruction (and throws)
	bool failed = false;
public:
	FString failReason;		// (why the function is left to the interpreter)
private:
	void Fail(const char *reason, int i) { if (!failed) failReason.Format("%s at instruction %d (op %d)", reason, i, i >= 0 && i < codeSize ? code[i].op : -1); failed = true; }
	int current = -1;

	void JumpTo(struct sljit_jump *jump, int target) { if (jump) pending.push_back({ jump, target, current }); else Fail("no jump", current); }
	void Error(struct sljit_jump *jump) { if (jump) errorJumps.push_back(jump); else Fail("no jump", current); }
	// (throwReason -1: the interpreter runs the instruction - and throws; -2: the error exit; else this VM abort)
	SlowPath &NewSlowPath(int op, int resume, int throwReason = -1) { slowPaths.push_back({ {}, op, resume, throwReason }); return slowPaths.back(); }
	void Slow(SlowPath &path, struct sljit_jump *jump) { if (jump) path.from.push_back(jump); else Fail("no jump", current); }

	void EmitStep(int i);
	void EmitStepBranch(int i);
	void EmitThrow(int i, int reason);
	void EmitInstruction(int i, int &next);

	// The PARAM / PARAMI instructions since the last call: the types of a direct native call's arguments
	std::vector<const VMOP *> paramOps;
	// Locals: 16 bytes of scratch (float conversions, the result while a full frame is popped), the argument block of
	// direct native calls, the VMReturns of script calls, then (a simple frame) the VM frame, 16 byte aligned
	enum { LocalTemp = 0, LocalNative = 16, LocalReturns = LocalNative + (int)sizeof(JitArm32NativeArgs),
		LocalFrame = LocalReturns + MAX_RETURNS * (int)sizeof(VMReturn), MaxSimpleFrame = 8192 };
	bool simpleFrame = false;	// the VM frame is in the locals (else the interpreter's frame stack)

	void EmitPrologue();
	void EmitReturn(sljit_s32 src, sljit_sw srcw);
	void EmitScriptCall(int i, VMScriptFunction *target);
	// A register's offset from the frame (what FillReturns points a VMReturn at)
	sljit_sw RegAddress(int type, int regnum) const
	{
		switch (type & REGT_TYPE)
		{
		case REGT_INT:		return offD + 4 * regnum;
		case REGT_FLOAT:	return offF + 8 * regnum;
		case REGT_STRING:	return offS + (int)sizeof(FString) * regnum;
		default:			return offA + 4 * regnum;
		}
	}

	struct NativeArg { int kind; int word; int slot; };	// kind 0: 32 bits, 1: double; word: in JitArm32NativeArgs::w; slot: the parameter slot
	bool LayOutNativeCall(int i, VMNativeFunction *target, std::vector<NativeArg> &args, std::vector<int> &retWords, int &stackWords);
	void EmitNativeCall(int i, VMNativeFunction *target);
	void EmitVMCall(int i);
	void EmitVtbl(int i);
	void EmitLoad(int i, bool regOffset);
	void EmitStore(int i, bool regOffset);
	void EmitParam(int i);
	void EmitRet(int i);
	void EmitReturnCount(int retnum);
	void EmitIntCompare(int i, sljit_s32 cond, sljit_s32 s1, sljit_sw s1w, sljit_s32 s2, sljit_sw s2w);
	void EmitFloatCompare(int i, int kind, sljit_s32 s1, sljit_sw s1w, sljit_s32 s2, sljit_sw s2w);
	void EmitCopyWords(sljit_s32 dst, sljit_sw dstw, sljit_s32 src, sljit_sw srcw, int words);
	void EmitFloatToMem32(sljit_s32 fsrc, sljit_sw fsrcw, sljit_s32 dst, sljit_sw dstw);
	void EmitMem32ToFloat(sljit_s32 src, sljit_sw srcw, sljit_s32 fdst, sljit_sw fdstw);
};

// The interpreter runs instruction i (vmexec.cpp); a thrown exception goes to the error exit
void JitArm32Compiler::EmitStep(int i)
{
	sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R0), REG(SLJIT_S0));
	sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R1), IMM(&code[i]));
	sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R2), REG(SLJIT_S1));
	sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R3), REG(SLJIT_S2));
	sljit_emit_icall(cc, SLJIT_CALL, SLJIT_ARGS4(W, P, P, P, W), IMM(SLJIT_FUNC_ADDR(JitArm32Step)));
	Error(sljit_emit_cmp(cc, SLJIT_NOT_EQUAL, REG(SLJIT_R0), IMM(0)));
}

// A VM abort of instruction i (JitArm32Throw), then the error exit
void JitArm32Compiler::EmitThrow(int i, int reason)
{
	sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R0), REG(SLJIT_S0));
	sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R1), IMM(&code[i]));
	sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R2), IMM(reason));
	sljit_emit_icall(cc, SLJIT_CALL, SLJIT_ARGS3(W, P, P, W), IMM(SLJIT_FUNC_ADDR(JitArm32Throw)));
	Error(sljit_emit_jump(cc, SLJIT_JUMP));
}

// A comparison the interpreter runs: CMPJMP leaves f->PC at the JMP that follows (not taken: skipped) or at its
// target - 1 (taken: falls into the JMP, which goes there)
void JitArm32Compiler::EmitStepBranch(int i)
{
	EmitStep(i);
	sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R0), MEMB(SLJIT_S0, myoffsetof(VMFrame, PC)));
	JumpTo(sljit_emit_cmp(cc, SLJIT_EQUAL, REG(SLJIT_R0), IMM(&code[i + 1])), i + 2);
}

// Copies 32-bit words (bit exact; for doubles where the address may not be 8 byte aligned)
void JitArm32Compiler::EmitCopyWords(sljit_s32 dst, sljit_sw dstw, sljit_s32 src, sljit_sw srcw, int words)
{
	for (int w = 0; w < words; w++)
	{
		sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R3), src, srcw + 4 * w);
		sljit_emit_op1(cc, SLJIT_MOV, dst, dstw + 4 * w, REG(SLJIT_R3));
	}
}

// double (register or frame memory) -> float in 32 bits of any memory (through the stack: no VFP access to a
// possibly unaligned address)
void JitArm32Compiler::EmitFloatToMem32(sljit_s32 fsrc, sljit_sw fsrcw, sljit_s32 dst, sljit_sw dstw)
{
	sljit_emit_fop1(cc, SLJIT_CONV_F32_FROM_F64, REG(SLJIT_FR0), fsrc, fsrcw);
	sljit_emit_fop1(cc, SLJIT_MOV_F32, LOCAL(0), REG(SLJIT_FR0));
	sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R3), LOCAL(0));
	sljit_emit_op1(cc, SLJIT_MOV, dst, dstw, REG(SLJIT_R3));
}

// float in 32 bits of any memory -> double (frame memory)
void JitArm32Compiler::EmitMem32ToFloat(sljit_s32 src, sljit_sw srcw, sljit_s32 fdst, sljit_sw fdstw)
{
	sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R3), src, srcw);
	sljit_emit_op1(cc, SLJIT_MOV, LOCAL(0), REG(SLJIT_R3));
	sljit_emit_fop1(cc, SLJIT_CONV_F64_FROM_F32, REG(SLJIT_FR0), LOCAL(0));
	sljit_emit_fop1(cc, SLJIT_MOV_F64, fdst, fdstw, REG(SLJIT_FR0));
}

// CMPJMP(test): the JMP that follows runs when test == (A & CMP_CHECK), else it is skipped
void JitArm32Compiler::EmitIntCompare(int i, sljit_s32 cond, sljit_s32 s1, sljit_sw s1w, sljit_s32 s2, sljit_sw s2w)
{
	const VMOP *pc = &code[i];
	const sljit_s32 skipIf = (A & CMP_CHECK) ? (cond ^ 1) : cond;
	sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R0), s1, s1w);
	if (s2 != SLJIT_IMM)
	{
		sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R1), s2, s2w);
		s2 = SLJIT_R1;
		s2w = 0;
	}
	JumpTo(sljit_emit_cmp(cc, skipIf, REG(SLJIT_R0), s2, s2w), i + 2);
}

// kind: 0 EQF, 1 LTF, 2 LEF (with CMP_APPROX the interpreter's epsilon tests); false when unordered (NaN), as in C
void JitArm32Compiler::EmitFloatCompare(int i, int kind, sljit_s32 s1, sljit_sw s1w, sljit_s32 s2, sljit_sw s2w)
{
	const VMOP *pc = &code[i];
	sljit_s32 cond;
	sljit_emit_fop1(cc, SLJIT_MOV_F64, REG(SLJIT_FR0), s1, s1w);
	sljit_emit_fop1(cc, SLJIT_MOV_F64, REG(SLJIT_FR1), s2, s2w);
	if (A & CMP_APPROX)
	{
		if (kind == 0)
		{
			// fabs(c - b) < EQUAL_EPSILON (s1 is b, s2 is c)
			sljit_emit_fop2(cc, SLJIT_SUB_F64, REG(SLJIT_FR1), REG(SLJIT_FR1), REG(SLJIT_FR0));
			sljit_emit_fop1(cc, SLJIT_ABS_F64, REG(SLJIT_FR1), REG(SLJIT_FR1));
			sljit_emit_fop1(cc, SLJIT_MOV_F64, REG(SLJIT_FR0), MEMABS(&JitEpsilon));
			// test: FR1 < FR0
			const sljit_s32 skipIf = (A & CMP_CHECK) ? SLJIT_UNORDERED_OR_GREATER_EQUAL : SLJIT_ORDERED_LESS;
			JumpTo(sljit_emit_fcmp(cc, skipIf, REG(SLJIT_FR1), REG(SLJIT_FR0)), i + 2);
			return;
		}
		// (b - c) < -EQUAL_EPSILON / <= -EQUAL_EPSILON
		sljit_emit_fop2(cc, SLJIT_SUB_F64, REG(SLJIT_FR0), REG(SLJIT_FR0), REG(SLJIT_FR1));
		sljit_emit_fop1(cc, SLJIT_MOV_F64, REG(SLJIT_FR1), MEMABS(&JitNegEpsilon));
	}
	cond = kind == 0 ? SLJIT_ORDERED_EQUAL : kind == 1 ? SLJIT_ORDERED_LESS : SLJIT_ORDERED_LESS_EQUAL;
	const sljit_s32 skipIf = (A & CMP_CHECK) ? (cond ^ 1) : cond;
	JumpTo(sljit_emit_fcmp(cc, skipIf, REG(SLJIT_FR0), REG(SLJIT_FR1)), i + 2);
}

// L* / L*_R: B is the pointer (null: the interpreter throws X_READ_NIL), the offset konstd[C] or reg.d[C]
void JitArm32Compiler::EmitLoad(int i, bool regOffset)
{
	const VMOP *pc = &code[i];
	sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R0), REGA(B));
	auto &slow = NewSlowPath(i, i + 1);
	Slow(slow, sljit_emit_cmp(cc, SLJIT_EQUAL, REG(SLJIT_R0), IMM(0)));

	sljit_s32 mem;
	sljit_sw memw;
	if (regOffset)
	{
		sljit_emit_op2(cc, SLJIT_ADD, REG(SLJIT_R0), REG(SLJIT_R0), REGD(C));
		mem = SLJIT_MEM1(SLJIT_R0);
		memw = 0;
	}
	else
	{
		mem = SLJIT_MEM1(SLJIT_R0);
		memw = konstd[C];
	}

	switch (pc->op)
	{
	case OP_LB: case OP_LB_R:	sljit_emit_op1(cc, SLJIT_MOV_S8, REG(SLJIT_R1), mem, memw); sljit_emit_op1(cc, SLJIT_MOV, REGD(A), REG(SLJIT_R1)); break;
	case OP_LBU: case OP_LBU_R:	sljit_emit_op1(cc, SLJIT_MOV_U8, REG(SLJIT_R1), mem, memw); sljit_emit_op1(cc, SLJIT_MOV, REGD(A), REG(SLJIT_R1)); break;
	case OP_LH: case OP_LH_R:	sljit_emit_op1(cc, SLJIT_MOV_S16, REG(SLJIT_R1), mem, memw); sljit_emit_op1(cc, SLJIT_MOV, REGD(A), REG(SLJIT_R1)); break;
	case OP_LHU: case OP_LHU_R:	sljit_emit_op1(cc, SLJIT_MOV_U16, REG(SLJIT_R1), mem, memw); sljit_emit_op1(cc, SLJIT_MOV, REGD(A), REG(SLJIT_R1)); break;
	case OP_LW: case OP_LW_R:	sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R1), mem, memw); sljit_emit_op1(cc, SLJIT_MOV, REGD(A), REG(SLJIT_R1)); break;
	case OP_LP: case OP_LP_R:	sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R1), mem, memw); sljit_emit_op1(cc, SLJIT_MOV, REGA(A), REG(SLJIT_R1)); break;
	case OP_LO: case OP_LO_R:
	{
		// GC::ReadBarrier: an object that wants to die reads as null
		sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R1), mem, memw);
		struct sljit_jump *isnull = sljit_emit_cmp(cc, SLJIT_EQUAL, REG(SLJIT_R1), IMM(0));
		sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R2), MEMB(SLJIT_R1, myoffsetof(DObject, ObjectFlags)));
		sljit_emit_op2u(cc, SLJIT_AND | SLJIT_SET_Z, REG(SLJIT_R2), IMM(OF_EuthanizeMe));
		struct sljit_jump *alive = sljit_emit_jump(cc, SLJIT_ZERO);
		sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R1), IMM(0));
		struct sljit_label *done = sljit_emit_label(cc);
		sljit_set_label(isnull, done);
		sljit_set_label(alive, done);
		sljit_emit_op1(cc, SLJIT_MOV, REGA(A), REG(SLJIT_R1));
		break;
	}
	case OP_LSP: case OP_LSP_R:	EmitMem32ToFloat(mem, memw, REGF(A)); break;
	case OP_LDP: case OP_LDP_R:	EmitCopyWords(REGF(A), mem, memw, 2); break;
	case OP_LV2: case OP_LV2_R:	EmitCopyWords(REGF(A), mem, memw, 4); break;
	case OP_LV3: case OP_LV3_R:	EmitCopyWords(REGF(A), mem, memw, 6); break;
	case OP_LV4: case OP_LV4_R:	EmitCopyWords(REGF(A), mem, memw, 8); break;
	case OP_LFV2: case OP_LFV2_R:
	case OP_LFV3: case OP_LFV3_R:
	case OP_LFV4: case OP_LFV4_R:
	{
		const int n = (pc->op == OP_LFV2 || pc->op == OP_LFV2_R) ? 2 : (pc->op == OP_LFV3 || pc->op == OP_LFV3_R) ? 3 : 4;
		for (int k = 0; k < n; k++)
			EmitMem32ToFloat(mem, memw + 4 * k, REGF(A + k));
		break;
	}
	default:
		Fail("unexpected opcode", i);
		break;
	}
}

// S* / S*_R: A is the pointer (null: the interpreter throws X_WRITE_NIL), B the value, the offset konstd[C] or reg.d[C]
void JitArm32Compiler::EmitStore(int i, bool regOffset)
{
	const VMOP *pc = &code[i];
	sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R0), REGA(A));
	auto &slow = NewSlowPath(i, i + 1);
	Slow(slow, sljit_emit_cmp(cc, SLJIT_EQUAL, REG(SLJIT_R0), IMM(0)));

	sljit_s32 mem = SLJIT_MEM1(SLJIT_R0);
	sljit_sw memw = 0;
	if (regOffset)
		sljit_emit_op2(cc, SLJIT_ADD, REG(SLJIT_R0), REG(SLJIT_R0), REGD(C));
	else
		memw = konstd[C];

	switch (pc->op)
	{
	case OP_SB: case OP_SB_R:	sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R1), REGD(B)); sljit_emit_op1(cc, SLJIT_MOV_U8, mem, memw, REG(SLJIT_R1)); break;
	case OP_SH: case OP_SH_R:	sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R1), REGD(B)); sljit_emit_op1(cc, SLJIT_MOV_U16, mem, memw, REG(SLJIT_R1)); break;
	case OP_SW: case OP_SW_R:	sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R1), REGD(B)); sljit_emit_op1(cc, SLJIT_MOV, mem, memw, REG(SLJIT_R1)); break;
	case OP_SP: case OP_SP_R:	sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R1), REGA(B)); sljit_emit_op1(cc, SLJIT_MOV, mem, memw, REG(SLJIT_R1)); break;
	case OP_SSP: case OP_SSP_R:	EmitFloatToMem32(REGF(B), mem, memw); break;
	case OP_SDP: case OP_SDP_R:	EmitCopyWords(mem, memw, REGF(B), 2); break;
	case OP_SV2: case OP_SV2_R:	EmitCopyWords(mem, memw, REGF(B), 4); break;
	case OP_SV3: case OP_SV3_R:	EmitCopyWords(mem, memw, REGF(B), 6); break;
	case OP_SV4: case OP_SV4_R:	EmitCopyWords(mem, memw, REGF(B), 8); break;
	case OP_SFV2: case OP_SFV2_R:
	case OP_SFV3: case OP_SFV3_R:
	case OP_SFV4: case OP_SFV4_R:
	{
		const int n = (pc->op == OP_SFV2 || pc->op == OP_SFV2_R) ? 2 : (pc->op == OP_SFV3 || pc->op == OP_SFV3_R) ? 3 : 4;
		for (int k = 0; k < n; k++)
			EmitFloatToMem32(REGF(B + k), mem, memw + 4 * k);
		break;
	}
	default:
		Fail("unexpected opcode", i);
		break;
	}
}

// PARAM / PARAMI: the next parameter slot of the frame (f->NumParam++, as the interpreter, whose CALL takes them)
void JitArm32Compiler::EmitParam(int i)
{
	const VMOP *pc = &code[i];
	int slots = 1;
	if (pc->op == OP_PARAM && A == (REGT_FLOAT | REGT_MULTIREG2)) slots = 2;
	else if (pc->op == OP_PARAM && A == (REGT_FLOAT | REGT_MULTIREG3)) slots = 3;
	else if (pc->op == OP_PARAM && A == (REGT_FLOAT | REGT_MULTIREG4)) slots = 4;

	// R1 = frame + NumParam * 8 (the slot is at R1 + offParam); NumParam += slots
	const sljit_sw offNumParam = myoffsetof(VMFrame, NumParam);
	sljit_emit_op1(cc, SLJIT_MOV_U16, REG(SLJIT_R0), MEMB(SLJIT_S0, offNumParam));
	sljit_emit_op2(cc, SLJIT_ADD, REG(SLJIT_R2), REG(SLJIT_R0), IMM(slots));
	sljit_emit_op1(cc, SLJIT_MOV_U16, MEMB(SLJIT_S0, offNumParam), REG(SLJIT_R2));
	sljit_emit_op2(cc, SLJIT_SHL, REG(SLJIT_R1), REG(SLJIT_R0), IMM(3));
	sljit_emit_op2(cc, SLJIT_ADD, REG(SLJIT_R1), REG(SLJIT_R1), REG(SLJIT_S0));
	const sljit_s32 slot = SLJIT_MEM1(SLJIT_R1);
	const sljit_sw slotw = offParam;

	auto storeWord = [&](sljit_s32 src, sljit_sw srcw)
	{
		sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R2), src, srcw);
		sljit_emit_op1(cc, SLJIT_MOV, slot, slotw, REG(SLJIT_R2));
	};
	auto storeAddress = [&](sljit_sw frameOffset)
	{
		sljit_emit_op2(cc, SLJIT_ADD, REG(SLJIT_R2), REG(SLJIT_S0), IMM(frameOffset));
		sljit_emit_op1(cc, SLJIT_MOV, slot, slotw, REG(SLJIT_R2));
	};

	if (pc->op == OP_PARAMI)
	{
		storeWord(IMM(ABCs));
		return;
	}
	const int b = BC;
	switch (A)
	{
	case REGT_NIL:									storeWord(IMM(0)); break;
	case REGT_INT:									storeWord(REGD(b)); break;
	case REGT_INT | REGT_ADDROF:					storeAddress(offD + 4 * b); break;
	case REGT_INT | REGT_KONST:						storeWord(IMM(konstd[b])); break;
	case REGT_STRING:
	case REGT_STRING | REGT_ADDROF:					storeAddress(offS + (int)sizeof(FString) * b); break;
	case REGT_STRING | REGT_KONST:					storeWord(IMM(&konsts[b])); break;
	case REGT_POINTER:								storeWord(REGA(b)); break;
	case REGT_POINTER | REGT_ADDROF:				storeAddress(offA + 4 * b); break;
	case REGT_POINTER | REGT_KONST:					storeWord(IMM(konsta[b].v)); break;
	case REGT_FLOAT | REGT_ADDROF:					storeAddress(offF + 8 * b); break;
	case REGT_FLOAT:
	case REGT_FLOAT | REGT_MULTIREG2:
	case REGT_FLOAT | REGT_MULTIREG3:
	case REGT_FLOAT | REGT_MULTIREG4:
		for (int k = 0; k < slots; k++)
		{
			sljit_emit_fop1(cc, SLJIT_MOV_F64, REG(SLJIT_FR0), REGF(b + k));
			sljit_emit_fop1(cc, SLJIT_MOV_F64, slot, slotw + 8 * k, REG(SLJIT_FR0));
		}
		break;
	case REGT_FLOAT | REGT_KONST:
		sljit_emit_fop1(cc, SLJIT_MOV_F64, REG(SLJIT_FR0), KF(b));
		sljit_emit_fop1(cc, SLJIT_MOV_F64, slot, slotw, REG(SLJIT_FR0));
		break;
	default:
		Fail("unexpected PARAM type", i);	// (the interpreter's errors: never generated)
		break;
	}
}

// The value of a final RET / RETI: retnum < numret ? retnum + 1 : numret
void JitArm32Compiler::EmitReturnCount(int retnum)
{
	sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R0), IMM(retnum + 1));
	struct sljit_jump *fits = sljit_emit_cmp(cc, SLJIT_SIG_LESS_EQUAL, REG(SLJIT_R0), REG(SLJIT_S2));
	sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R0), REG(SLJIT_S2));
	sljit_set_label(fits, sljit_emit_label(cc));
	EmitReturn(REG(SLJIT_R0));
}

void JitArm32Compiler::EmitRet(int i)
{
	const VMOP *pc = &code[i];
	if (pc->op == OP_RET && B == REGT_NIL)
	{
		EmitReturn(IMM(0));
		return;
	}
	const int retnum = A & ~RET_FINAL;
	// if (retnum < numret) set ret[retnum]
	struct sljit_jump *skip = sljit_emit_cmp(cc, SLJIT_SIG_LESS_EQUAL, REG(SLJIT_S2), IMM(retnum));
	if (pc->op == OP_RET)
	{
		sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R0), REG(SLJIT_S0));
		sljit_emit_op2(cc, SLJIT_ADD, REG(SLJIT_R1), REG(SLJIT_S1), IMM(retnum * (int)sizeof(VMReturn)));
		sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R2), IMM(B));
		sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R3), IMM(C));
		sljit_emit_icall(cc, SLJIT_CALL, SLJIT_ARGS4V(P, P, W, W), IMM(SLJIT_FUNC_ADDR(JitArm32SetReturn)));
	}
	else
	{
		// RETI: ret[retnum].SetInt(BCs)
		sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R0), MEMB(SLJIT_S1, retnum * (int)sizeof(VMReturn) + myoffsetof(VMReturn, Location)));
		sljit_emit_op1(cc, SLJIT_MOV, MEMB(SLJIT_R0, 0), IMM(BCs));
	}
	sljit_set_label(skip, sljit_emit_label(cc));
	if (A & RET_FINAL)
		EmitReturnCount(retnum);
}

// The VM frame (see JitArm32Entry). S0 is params on entry, the frame after this.
void JitArm32Compiler::EmitPrologue()
{
	if (!simpleFrame)
	{
		sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R0), IMM(sfunc));
		sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R1), REG(SLJIT_S0));
		sljit_emit_icall(cc, SLJIT_CALL, SLJIT_ARGS2(P, P, P), IMM(SLJIT_FUNC_ADDR(JitArm32AllocFrame)));
		struct sljit_jump *allocated = sljit_emit_cmp(cc, SLJIT_NOT_EQUAL, REG(SLJIT_R0), IMM(0));
		sljit_emit_return(cc, SLJIT_MOV, IMM(-1));	// (no frame to pop)
		sljit_set_label(allocated, sljit_emit_label(cc));
		sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_S0), REG(SLJIT_R0));
		return;
	}

	// VMCalls[0]++ (as Exec does)
	sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R0), SLJIT_MEM0(), (sljit_sw)&VMCalls[0]);
	sljit_emit_op2(cc, SLJIT_ADD, REG(SLJIT_R0), REG(SLJIT_R0), IMM(1));
	sljit_emit_op1(cc, SLJIT_MOV, SLJIT_MEM0(), (sljit_sw)&VMCalls[0], REG(SLJIT_R0));

	// The frame: 16 byte aligned (VMFrame::GetParam) in the locals; R3 = params
	sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R3), REG(SLJIT_S0));
	sljit_get_local_base(cc, REG(SLJIT_R0), LocalFrame + 15);
	sljit_emit_op2(cc, SLJIT_AND, REG(SLJIT_S0), REG(SLJIT_R0), IMM(~15));

	// Its header: what VMRegisters, JitArm32Step and the stack trace read
	sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R0), IMM(0));
	sljit_emit_op1(cc, SLJIT_MOV, MEMB(SLJIT_S0, myoffsetof(VMFrame, ParentFrame)), REG(SLJIT_R0));
	sljit_emit_op1(cc, SLJIT_MOV, MEMB(SLJIT_S0, myoffsetof(VMFrame, PC)), REG(SLJIT_R0));
	sljit_emit_op1(cc, SLJIT_MOV_U16, MEMB(SLJIT_S0, myoffsetof(VMFrame, NumParam)), REG(SLJIT_R0));
	sljit_emit_op1(cc, SLJIT_MOV, MEMB(SLJIT_S0, myoffsetof(VMFrame, Func)), IMM(sfunc));
	sljit_emit_op1(cc, SLJIT_MOV_U8, MEMB(SLJIT_S0, myoffsetof(VMFrame, NumRegD)), IMM(sfunc->NumRegD));
	sljit_emit_op1(cc, SLJIT_MOV_U8, MEMB(SLJIT_S0, myoffsetof(VMFrame, NumRegF)), IMM(sfunc->NumRegF));
	sljit_emit_op1(cc, SLJIT_MOV_U8, MEMB(SLJIT_S0, myoffsetof(VMFrame, NumRegS)), IMM(sfunc->NumRegS));
	sljit_emit_op1(cc, SLJIT_MOV_U8, MEMB(SLJIT_S0, myoffsetof(VMFrame, NumRegA)), IMM(sfunc->NumRegA));
	sljit_emit_op1(cc, SLJIT_MOV_U16, MEMB(SLJIT_S0, myoffsetof(VMFrame, MaxParam)), IMM(sfunc->MaxParam));

	// The arguments, as VMFillParams puts them into the registers
	int regd = 0, regf = 0, rega = 0;
	for (int k = 0; k < sfunc->NumArgs; k++)
	{
		const sljit_sw from = k * (int)sizeof(VMValue);
		const int type = sfunc->RegTypes[k];
		if (type == REGT_INT)
		{
			sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R0), MEMB(SLJIT_R3, from));
			sljit_emit_op1(cc, SLJIT_MOV, REGD(regd), REG(SLJIT_R0));
			regd++;
		}
		else if (type < REGT_STRING)
		{
			sljit_emit_fop1(cc, SLJIT_MOV_F64, REG(SLJIT_FR0), MEMB(SLJIT_R3, from));
			sljit_emit_fop1(cc, SLJIT_MOV_F64, REGF(regf), REG(SLJIT_FR0));
			regf++;
		}
		else
		{
			sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R0), MEMB(SLJIT_R3, from));
			sljit_emit_op1(cc, SLJIT_MOV, REGA(rega), REG(SLJIT_R0));
			rega++;
		}
	}
	if (regd > sfunc->NumRegD || regf > sfunc->NumRegF || rega > sfunc->NumRegA)
	{
		Fail("more arguments than registers", -1);
		return;
	}

	// Zeroes in the other registers (AllocFrame clears the frame): F, A, D follow each other (no S registers)
	struct Range { int from, to; };
	Range ranges[3] = { { offF + 8 * regf, offS }, { offA + 4 * rega, offD }, { offD + 4 * regd, offD + 4 * sfunc->NumRegD } };
	std::vector<Range> merged;
	for (auto &r : ranges)
	{
		if (r.from >= r.to) continue;
		if (!merged.empty() && merged.back().to == r.from) merged.back().to = r.to;
		else merged.push_back(r);
	}
	sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R0), IMM(0));
	for (auto &r : merged)
	{
		const int words = (r.to - r.from) / 4;
		if (words <= 16)
		{
			for (int w = 0; w < words; w++)
				sljit_emit_op1(cc, SLJIT_MOV, MEMB(SLJIT_S0, r.from + 4 * w), REG(SLJIT_R0));
			continue;
		}
		sljit_emit_op2(cc, SLJIT_ADD, REG(SLJIT_R1), REG(SLJIT_S0), IMM(r.from));
		sljit_emit_op2(cc, SLJIT_ADD, REG(SLJIT_R2), REG(SLJIT_S0), IMM(r.to));
		struct sljit_label *loop = sljit_emit_label(cc);
		sljit_emit_op1(cc, SLJIT_MOV, MEMB(SLJIT_R1, 0), REG(SLJIT_R0));
		sljit_emit_op2(cc, SLJIT_ADD, REG(SLJIT_R1), REG(SLJIT_R1), IMM(4));
		sljit_set_label(sljit_emit_cmp(cc, SLJIT_LESS, REG(SLJIT_R1), REG(SLJIT_R2)), loop);
	}
}

// Returns src (an immediate or a register): a full frame is popped first
void JitArm32Compiler::EmitReturn(sljit_s32 src, sljit_sw srcw)
{
	if (simpleFrame)
	{
		sljit_emit_return(cc, SLJIT_MOV, src, srcw);
		return;
	}
	if (src != SLJIT_IMM)
		sljit_emit_op1(cc, SLJIT_MOV, LOCAL(LocalTemp), src, srcw);
	sljit_emit_icall(cc, SLJIT_CALL, SLJIT_ARGS0V(), IMM(SLJIT_FUNC_ADDR(JitArm32PopFrame)));
	if (src != SLJIT_IMM)
		sljit_emit_return(cc, SLJIT_MOV, LOCAL(LocalTemp));
	else
		sljit_emit_return(cc, SLJIT_MOV, src, srcw);
}

// CALL / CALL_K of a script function (target: CALL_K's; null: whatever CALL's register holds): its compiled code
// directly, with the VMReturns the interpreter's FillReturns would make; through JitCall when it is not compiled
// (yet: the first call compiles it) or the register holds a native
void JitArm32Compiler::EmitScriptCall(int i, VMScriptFunction *target)
{
	const VMOP *pc = &code[i];
	const VMOP *retval = pc + 1;
	bool results = C <= MAX_RETURNS;
	for (int r = 0; results && r < C; r++)
		results = i + 1 + r < codeSize && retval[r].op == OP_RESULT && !(retval[r].b & REGT_KONST);
	if (!results)
	{
		EmitVMCall(i);	// (the interpreter's asserts)
		return;
	}

	std::vector<struct sljit_jump *> viaJitCall;
	if (target != nullptr)
	{
		sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R3), SLJIT_MEM0(), (sljit_sw)&target->JitArm32Code);
	}
	else
	{
		sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R2), REGA(A));
		sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R0), MEMB(SLJIT_R2, myoffsetof(VMFunction, VarFlags)));
		sljit_emit_op2u(cc, SLJIT_AND | SLJIT_SET_Z, REG(SLJIT_R0), IMM(VARF_Native));
		viaJitCall.push_back(sljit_emit_jump(cc, SLJIT_NOT_ZERO));
		sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R3), MEMB(SLJIT_R2, myoffsetof(VMScriptFunction, JitArm32Code)));
	}
	viaJitCall.push_back(sljit_emit_cmp(cc, SLJIT_EQUAL, REG(SLJIT_R3), IMM(0)));

	// R0 = the parameters (frame + offParam + (NumParam - B) * 8); NumParam -= B
	const sljit_sw offNumParam = myoffsetof(VMFrame, NumParam);
	sljit_emit_op1(cc, SLJIT_MOV_U16, REG(SLJIT_R0), MEMB(SLJIT_S0, offNumParam));
	sljit_emit_op2(cc, SLJIT_SUB, REG(SLJIT_R0), REG(SLJIT_R0), IMM(B));
	sljit_emit_op1(cc, SLJIT_MOV_U16, MEMB(SLJIT_S0, offNumParam), REG(SLJIT_R0));
	sljit_emit_op2(cc, SLJIT_SHL, REG(SLJIT_R0), REG(SLJIT_R0), IMM(3));
	sljit_emit_op2(cc, SLJIT_ADD, REG(SLJIT_R0), REG(SLJIT_R0), REG(SLJIT_S0));
	sljit_emit_op2(cc, SLJIT_ADD, REG(SLJIT_R0), REG(SLJIT_R0), IMM(offParam));

	// R1 = the VMReturns of the RESULTs
	for (int r = 0; r < C; r++)
	{
		const sljit_sw at = LocalReturns + r * (int)sizeof(VMReturn);
		sljit_emit_op2(cc, SLJIT_ADD, REG(SLJIT_R1), REG(SLJIT_S0), IMM(RegAddress(retval[r].b, retval[r].c)));
		sljit_emit_op1(cc, SLJIT_MOV, LOCAL(at + myoffsetof(VMReturn, Location)), REG(SLJIT_R1));
		sljit_emit_op1(cc, SLJIT_MOV_U8, LOCAL(at + myoffsetof(VMReturn, RegType)), IMM(retval[r].b));
	}
	sljit_get_local_base(cc, REG(SLJIT_R1), LocalReturns);
	sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R2), IMM(C));
	sljit_emit_icall(cc, SLJIT_CALL, SLJIT_ARGS3(W, P, P, W), REG(SLJIT_R3));
	auto &failed = NewSlowPath(i, i + 1, -2);	// (-2: only the error exit, f->PC set first)
	Slow(failed, sljit_emit_cmp(cc, SLJIT_SIG_LESS, REG(SLJIT_R0), IMM(0)));
	struct sljit_jump *done = sljit_emit_jump(cc, SLJIT_JUMP);

	struct sljit_label *jitCall = sljit_emit_label(cc);
	for (auto jump : viaJitCall)
		sljit_set_label(jump, jitCall);
	EmitVMCall(i);
	sljit_set_label(done, sljit_emit_label(cc));
}

// VTBL: reg.a[a] = the virtual function C of the class of object B. A null object: X_READ_NIL; a class without
// virtuals: the interpreter's error.
void JitArm32Compiler::EmitVtbl(int i)
{
	const VMOP *pc = &code[i];
	sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R0), REGA(B));
	auto &nullObject = NewSlowPath(i, i + 1, X_READ_NIL);
	Slow(nullObject, sljit_emit_cmp(cc, SLJIT_EQUAL, REG(SLJIT_R0), IMM(0)));
	sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R1), MEMB(SLJIT_R0, myoffsetof(DObject, Class)));
	sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R2), MEMB(SLJIT_R1, myoffsetof(PClass, Virtuals) + myoffsetof(FArray, Count)));
	auto &noVirtuals = NewSlowPath(i, i + 1);
	Slow(noVirtuals, sljit_emit_cmp(cc, SLJIT_EQUAL, REG(SLJIT_R2), IMM(0)));
	sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R2), MEMB(SLJIT_R1, myoffsetof(PClass, Virtuals) + myoffsetof(FArray, Array)));
	sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R2), MEMB(SLJIT_R2, C * (int)sizeof(void *)));
	sljit_emit_op1(cc, SLJIT_MOV, REGA(A), REG(SLJIT_R2));
}

// CALL / CALL_K through the callee's JitCall (vmexec.cpp: JitArm32CallVM)
void JitArm32Compiler::EmitVMCall(int i)
{
	const VMOP *pc = &code[i];
	sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R0), REG(SLJIT_S0));
	sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R1), IMM(pc));
	if (pc->op == OP_CALL_K)
		sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R2), IMM(konsta[A].v));
	else
		sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R2), REGA(A));
	sljit_emit_icall(cc, SLJIT_CALL, SLJIT_ARGS3(W, P, P, P), IMM(SLJIT_FUNC_ADDR(JitArm32CallVM)));
	Error(sljit_emit_cmp(cc, SLJIT_NOT_EQUAL, REG(SLJIT_R0), IMM(0)));
}

// The AAPCS layout of a direct native call: what the x86-64 and arm64 JITs pass (no REGT_ADDROF of an int, pointer or
// float register; strings as FString *, vectors as their doubles), the results after the first one (or all of them
// when the first is no int, double or pointer) as pointers after the parameters. False: through JitCall instead.
bool JitArm32Compiler::LayOutNativeCall(int i, VMNativeFunction *target, std::vector<NativeArg> &args, std::vector<int> &retWords, int &stackWords)
{
	const VMOP *pc = &code[i];
	int ncrn = 0, nsaa = 0;
	auto word32 = [&]() -> int
	{
		if (ncrn < 4) return ncrn++;
		return 4 + nsaa++;
	};
	auto word64 = [&]() -> int
	{
		ncrn = (ncrn + 1) & ~1;
		if (ncrn <= 2) { int w = ncrn; ncrn += 2; return w; }
		ncrn = 4;
		nsaa = (nsaa + 1) & ~1;
		int w = 4 + nsaa;
		nsaa += 2;
		return w;
	};

	int slots = 0;
	for (const VMOP *op : paramOps)
	{
		if (op->op == OP_PARAMI) { args.push_back({ 0, word32(), slots }); slots++; continue; }
		switch (op->a)
		{
		case REGT_NIL: case REGT_INT: case REGT_INT | REGT_KONST: case REGT_STRING: case REGT_STRING | REGT_ADDROF:
		case REGT_STRING | REGT_KONST: case REGT_POINTER: case REGT_POINTER | REGT_KONST:
			args.push_back({ 0, word32(), slots });
			slots++;
			break;
		case REGT_FLOAT: case REGT_FLOAT | REGT_KONST:
			args.push_back({ 1, word64(), slots });
			slots++;
			break;
		case REGT_FLOAT | REGT_MULTIREG2: case REGT_FLOAT | REGT_MULTIREG3: case REGT_FLOAT | REGT_MULTIREG4:
		{
			const int n = (op->a & REGT_MULTIREG2) ? 2 : (op->a & REGT_MULTIREG3) ? 3 : 4;
			for (int k = 0; k < n; k++)
				args.push_back({ 1, word64(), slots + k });
			slots += n;
			break;
		}
		default:
			return false;
		}
	}
	if (slots != B)
		return false;	// (not the PARAMs of this call in a straight line)

	const VMOP *retval = pc + 1;
	for (int r = 0; r < C; r++)
	{
		if (i + 1 + r >= codeSize || retval[r].op != OP_RESULT || (retval[r].b & REGT_KONST))
			return false;
		const bool inRegister = r == 0 && (retval[r].b == REGT_INT || retval[r].b == REGT_FLOAT || retval[r].b == REGT_POINTER);
		retWords.push_back(inRegister ? -1 : word32());
	}
	stackWords = nsaa;
	return nsaa <= JitNativeStackWords;
}

void JitArm32Compiler::EmitNativeCall(int i, VMNativeFunction *target)
{
	const VMOP *pc = &code[i];
	std::vector<NativeArg> args;
	std::vector<int> retWords;
	int stackWords = 0;
	if (!LayOutNativeCall(i, target, args, retWords, stackWords))
	{
		EmitVMCall(i);
		return;
	}

	// R1 = the first parameter slot (frame + (NumParam - B) * 8 + offParam); NumParam -= B
	const sljit_sw offNumParam = myoffsetof(VMFrame, NumParam);
	sljit_emit_op1(cc, SLJIT_MOV_U16, REG(SLJIT_R0), MEMB(SLJIT_S0, offNumParam));
	sljit_emit_op2(cc, SLJIT_SUB, REG(SLJIT_R0), REG(SLJIT_R0), IMM(B));
	sljit_emit_op1(cc, SLJIT_MOV_U16, MEMB(SLJIT_S0, offNumParam), REG(SLJIT_R0));
	sljit_emit_op2(cc, SLJIT_SHL, REG(SLJIT_R1), REG(SLJIT_R0), IMM(3));
	sljit_emit_op2(cc, SLJIT_ADD, REG(SLJIT_R1), REG(SLJIT_R1), REG(SLJIT_S0));
	const sljit_sw slot0 = offParam;

	// A method: self (the first parameter) must not be null, as in the x86-64 and arm64 JITs
	if (target->ImplicitArgs > 0)
	{
		sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R2), MEMB(SLJIT_R1, slot0));
		auto &nullSelf = NewSlowPath(i, i + 1, X_READ_NIL);
		Slow(nullSelf, sljit_emit_cmp(cc, SLJIT_EQUAL, REG(SLJIT_R2), IMM(0)));
	}

	const sljit_sw block = LocalNative;
	auto wordAt = [&](int w) { return (sljit_sw)(block + (int)myoffsetof(JitArm32NativeArgs, w) + 4 * w); };
	sljit_emit_op1(cc, SLJIT_MOV, LOCAL(block + myoffsetof(JitArm32NativeArgs, func)), IMM(target));
	sljit_emit_op1(cc, SLJIT_MOV, LOCAL(block + myoffsetof(JitArm32NativeArgs, target)), IMM(target->DirectNativeCall));

	// The arguments from their parameter slots (PARAM wrote them: the int, the pointer, FString *, the double)
	for (auto &arg : args)
	{
		const sljit_sw from = slot0 + 8 * arg.slot;
		sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R2), MEMB(SLJIT_R1, from));
		sljit_emit_op1(cc, SLJIT_MOV, LOCAL(wordAt(arg.word)), REG(SLJIT_R2));
		if (arg.kind == 1)
		{
			sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R2), MEMB(SLJIT_R1, from + 4));
			sljit_emit_op1(cc, SLJIT_MOV, LOCAL(wordAt(arg.word + 1)), REG(SLJIT_R2));
		}
	}

	// The results after the first: pointers to their registers
	const VMOP *retval = pc + 1;
	for (int r = 0; r < C; r++)
	{
		if (retWords[r] < 0) continue;
		sljit_emit_op2(cc, SLJIT_ADD, REG(SLJIT_R2), REG(SLJIT_S0), IMM(RegAddress(retval[r].b, retval[r].c)));
		sljit_emit_op1(cc, SLJIT_MOV, LOCAL(wordAt(retWords[r])), REG(SLJIT_R2));
	}

	sljit_get_local_base(cc, REG(SLJIT_R0), block);	// (SP is no operand of arithmetic in sljit)
	sljit_emit_icall(cc, SLJIT_CALL, SLJIT_ARGS1(W, P),
		IMM(stackWords == 0 ? SLJIT_FUNC_ADDR(JitArm32CallNative4) :
			stackWords <= JitNativeFewStackWords ? SLJIT_FUNC_ADDR(JitArm32CallNativeFew) : SLJIT_FUNC_ADDR(JitArm32CallNativeStack)));
	auto &failed = NewSlowPath(i, i + 1, -2);	// (-2: only the error exit, f->PC set first)
	Slow(failed, sljit_emit_cmp(cc, SLJIT_NOT_EQUAL, REG(SLJIT_R0), IMM(0)));

	// The first result from r0 (r0:r1)
	if (C > 0 && retWords[0] < 0)
	{
		const sljit_sw ret = block + myoffsetof(JitArm32NativeArgs, ret);
		switch (retval[0].b)
		{
		case REGT_INT:		EmitCopyWords(REGD(retval[0].c), LOCAL(ret), 1); break;
		case REGT_POINTER:	EmitCopyWords(REGA(retval[0].c), LOCAL(ret), 1); break;
		case REGT_FLOAT:	EmitCopyWords(REGF(retval[0].c), LOCAL(ret), 2); break;
		}
	}
}

void JitArm32Compiler::EmitInstruction(int i, int &next)
{
	const VMOP *pc = &code[i];
	next = i + 1;

	switch (pc->op)
	{
	case OP_NOP:
		break;

	// Constants
	case OP_LI:		sljit_emit_op1(cc, SLJIT_MOV, REGD(A), IMM(BCs)); break;
	case OP_LK:		sljit_emit_op1(cc, SLJIT_MOV, REGD(A), IMM(konstd[BC])); break;
	case OP_LKF:	sljit_emit_fop1(cc, SLJIT_MOV_F64, REG(SLJIT_FR0), KF(BC)); sljit_emit_fop1(cc, SLJIT_MOV_F64, REGF(A), REG(SLJIT_FR0)); break;
	case OP_LKP:	sljit_emit_op1(cc, SLJIT_MOV, REGA(A), IMM(konsta[BC].v)); break;
	case OP_LK_R:
	case OP_LKP_R:
		sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R0), REGD(B));
		sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R1), IMM(pc->op == OP_LK_R ? (const void *)(konstd + C) : (const void *)(konsta + C)));
		sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R2), SLJIT_MEM2(SLJIT_R1, SLJIT_R0), 2);
		sljit_emit_op1(cc, SLJIT_MOV, pc->op == OP_LK_R ? SLJIT_MEM1(SLJIT_S0) : SLJIT_MEM1(SLJIT_S0),
			pc->op == OP_LK_R ? (sljit_sw)(offD + 4 * A) : (sljit_sw)(offA + 4 * A), REG(SLJIT_R2));
		break;
	case OP_LKF_R:
		sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R0), REGD(B));
		sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R1), IMM(konstf + C));
		sljit_emit_op2(cc, SLJIT_SHL, REG(SLJIT_R0), REG(SLJIT_R0), IMM(3));
		sljit_emit_op2(cc, SLJIT_ADD, REG(SLJIT_R1), REG(SLJIT_R1), REG(SLJIT_R0));
		sljit_emit_fop1(cc, SLJIT_MOV_F64, REG(SLJIT_FR0), MEMB(SLJIT_R1, 0));
		sljit_emit_fop1(cc, SLJIT_MOV_F64, REGF(A), REG(SLJIT_FR0));
		break;
	case OP_LFP:
		sljit_emit_op2(cc, SLJIT_ADD, REG(SLJIT_R0), REG(SLJIT_S0), IMM(offExtra));
		sljit_emit_op1(cc, SLJIT_MOV, REGA(A), REG(SLJIT_R0));
		break;

	// Loads and stores
	case OP_LB: case OP_LBU: case OP_LH: case OP_LHU: case OP_LW: case OP_LP: case OP_LO: case OP_LSP: case OP_LDP:
	case OP_LV2: case OP_LV3: case OP_LV4: case OP_LFV2: case OP_LFV3: case OP_LFV4:
		EmitLoad(i, false);
		break;
	case OP_LB_R: case OP_LBU_R: case OP_LH_R: case OP_LHU_R: case OP_LW_R: case OP_LP_R: case OP_LO_R: case OP_LSP_R: case OP_LDP_R:
	case OP_LV2_R: case OP_LV3_R: case OP_LV4_R: case OP_LFV2_R: case OP_LFV3_R: case OP_LFV4_R:
		EmitLoad(i, true);
		break;
	case OP_LBIT:
	{
		sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R0), REGA(B));
		auto &slow = NewSlowPath(i, i + 1);
		Slow(slow, sljit_emit_cmp(cc, SLJIT_EQUAL, REG(SLJIT_R0), IMM(0)));
		sljit_emit_op1(cc, SLJIT_MOV_U8, REG(SLJIT_R1), MEMB(SLJIT_R0, 0));
		sljit_emit_op2u(cc, SLJIT_AND | SLJIT_SET_Z, REG(SLJIT_R1), IMM(C));
		sljit_emit_op_flags(cc, SLJIT_MOV, REGD(A), SLJIT_NOT_ZERO);
		break;
	}
	case OP_SB: case OP_SH: case OP_SW: case OP_SP: case OP_SSP: case OP_SDP:
	case OP_SV2: case OP_SV3: case OP_SV4: case OP_SFV2: case OP_SFV3: case OP_SFV4:
		EmitStore(i, false);
		break;
	case OP_SB_R: case OP_SH_R: case OP_SW_R: case OP_SP_R: case OP_SSP_R: case OP_SDP_R:
	case OP_SV2_R: case OP_SV3_R: case OP_SV4_R: case OP_SFV2_R: case OP_SFV3_R: case OP_SFV4_R:
		EmitStore(i, true);
		break;

	// Moves
	case OP_MOVE:	EmitCopyWords(REGD(A), REGD(B), 1); break;
	case OP_MOVEA:	EmitCopyWords(REGA(A), REGA(B), 1); break;
	case OP_MOVEF:
	case OP_MOVEV2:
	case OP_MOVEV3:
	case OP_MOVEV4:
	{
		const int n = pc->op == OP_MOVEF ? 1 : pc->op == OP_MOVEV2 ? 2 : pc->op == OP_MOVEV3 ? 3 : 4;
		for (int k = 0; k < n; k++)
		{
			sljit_emit_fop1(cc, SLJIT_MOV_F64, REG(SLJIT_FR0), REGF(B + k));
			sljit_emit_fop1(cc, SLJIT_MOV_F64, REGF(A + k), REG(SLJIT_FR0));
		}
		break;
	}

	// Conversions
	case OP_CAST:
		if (C == CAST_I2F)
		{
			sljit_emit_fop1(cc, SLJIT_CONV_F64_FROM_S32, REG(SLJIT_FR0), REGD(B));
			sljit_emit_fop1(cc, SLJIT_MOV_F64, REGF(A), REG(SLJIT_FR0));
		}
		else if (C == CAST_F2I)
		{
			// (int)double: VCVT, round toward zero, saturating (what the compiled interpreter does on ARM)
			sljit_emit_fop1(cc, SLJIT_CONV_S32_FROM_F64, REG(SLJIT_R0), REGF(B));
			sljit_emit_op1(cc, SLJIT_MOV, REGD(A), REG(SLJIT_R0));
		}
		else if (C == CAST_F2U)
		{
			sljit_emit_op2(cc, SLJIT_ADD, REG(SLJIT_R0), REG(SLJIT_S0), IMM(offF + 8 * B));
			sljit_emit_icall(cc, SLJIT_CALL, SLJIT_ARGS1(W, P), IMM(SLJIT_FUNC_ADDR(JitArm32CastF2U)));
			sljit_emit_op1(cc, SLJIT_MOV, REGD(A), REG(SLJIT_R0));
		}
		else if (C == CAST_V42S)
		{
			sljit_emit_op2(cc, SLJIT_ADD, REG(SLJIT_R0), REG(SLJIT_S0), IMM(offS + (int)sizeof(FString) * A));
			sljit_emit_op2(cc, SLJIT_ADD, REG(SLJIT_R1), REG(SLJIT_S0), IMM(offF + 8 * B));
			sljit_emit_icall(cc, SLJIT_CALL, SLJIT_ARGS2V(P, P), IMM(SLJIT_FUNC_ADDR(JitArm32CastV42S)));
		}
		else
			EmitStep(i);
		break;
	case OP_CASTB:
		if (C == CASTB_I || C == CASTB_A)
		{
			sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R0), C == CASTB_I ? SLJIT_MEM1(SLJIT_S0) : SLJIT_MEM1(SLJIT_S0),
				C == CASTB_I ? (sljit_sw)(offD + 4 * B) : (sljit_sw)(offA + 4 * B));
			sljit_emit_op2u(cc, SLJIT_SUB | SLJIT_SET_Z, REG(SLJIT_R0), IMM(0));
			sljit_emit_op_flags(cc, SLJIT_MOV, REGD(A), SLJIT_NOT_ZERO);
		}
		else if (C == CASTB_F)
		{
			// f != 0 (true for NaN)
			sljit_emit_op1(cc, SLJIT_MOV, REGD(A), IMM(0));
			sljit_emit_fop1(cc, SLJIT_MOV_F64, REG(SLJIT_FR0), REGF(B));
			sljit_emit_fop1(cc, SLJIT_MOV_F64, REG(SLJIT_FR1), MEMABS(&JitZero));
			struct sljit_jump *zero = sljit_emit_fcmp(cc, SLJIT_ORDERED_EQUAL, REG(SLJIT_FR0), REG(SLJIT_FR1));
			sljit_emit_op1(cc, SLJIT_MOV, REGD(A), IMM(1));
			sljit_set_label(zero, sljit_emit_label(cc));
		}
		else
			EmitStep(i);
		break;

	// Flow
	case OP_JMP:
		JumpTo(sljit_emit_jump(cc, SLJIT_JUMP), i + 1 + JMPOFS(pc));
		break;
	case OP_TEST:
	case OP_TESTN:
		// the next instruction is skipped when reg.d[a] != BC (-reg.d[a] for TESTN)
		sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R0), REGD(A));
		JumpTo(sljit_emit_cmp(cc, SLJIT_NOT_EQUAL, REG(SLJIT_R0), IMM(pc->op == OP_TEST ? (int)BC : -(int)BC)), i + 2);
		break;
	case OP_IJMP:
	{
		// a table of JMPs follows; reg.d[a] selects one
		const int base = i + 1;
		sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R0), REGD(A));
		for (int k = 0; k < (int)BCs; k++)
		{
			if (base + k < codeSize && code[base + k].op == OP_JMP)
				JumpTo(sljit_emit_cmp(cc, SLJIT_EQUAL, REG(SLJIT_R0), IMM(k)), base + k + JMPOFS(&code[base + k]) + 1);
		}
		EmitThrow(i, X_OTHER);	// (not a JMP of the table: as the x86-64 and arm64 JITs)
		next = i + 1 + BCs;
		break;
	}
	case OP_PARAM:
		if ((A & REGT_ADDROF) && (A & REGT_MULTIREG))
			EmitStep(i);	// (the interpreter's I_Error)
		else
			EmitParam(i);
		paramOps.push_back(pc);
		break;
	case OP_PARAMI:
		EmitParam(i);
		paramOps.push_back(pc);
		break;
	case OP_CALL:
	case OP_CALL_K:
	{
		// A native with a direct entry: called with its own signature; other natives: their JitCall; script
		// functions (and whatever a register holds): their compiled code directly. Then past the RESULTs.
		VMFunction *target = pc->op == OP_CALL_K ? static_cast<VMFunction *>(konsta[A].v) : nullptr;
		VMNativeFunction *ntarget = target && (target->VarFlags & VARF_Native) ? static_cast<VMNativeFunction *>(target) : nullptr;
		if (ntarget && ntarget->DirectNativeCall)
			EmitNativeCall(i, ntarget);
		else if (pc->op == OP_CALL_K && target == nullptr)
			EmitStep(i);	// (the interpreter's crash: never generated)
		else if (ntarget)
			EmitVMCall(i);
		else
			EmitScriptCall(i, static_cast<VMScriptFunction *>(target));
		paramOps.clear();
		next = i + 1 + C;
		break;
	}
	case OP_VTBL:
		EmitVtbl(i);
		break;
	case OP_RET:
	case OP_RETI:
		EmitRet(i);
		break;
	case OP_RESULT:
		break;	// (skipped by the CALL before)

	case OP_BOUND:
	{
		sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R0), REGD(A));
		auto &slow = NewSlowPath(i, i + 1);
		Slow(slow, sljit_emit_cmp(cc, SLJIT_GREATER_EQUAL, REG(SLJIT_R0), IMM(BC)));	// (unsigned: negative too)
		break;
	}
	case OP_BOUND_K:
	case OP_BOUND_R:
	{
		sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R0), REGD(A));
		if (pc->op == OP_BOUND_R)
			sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R1), REGD(B));
		else
			sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R1), IMM(konstd[BC]));
		auto &slow = NewSlowPath(i, i + 1);
		Slow(slow, sljit_emit_cmp(cc, SLJIT_SIG_GREATER_EQUAL, REG(SLJIT_R0), REG(SLJIT_R1)));
		Slow(slow, sljit_emit_cmp(cc, SLJIT_SIG_LESS, REG(SLJIT_R0), IMM(0)));
		break;
	}
	case OP_NULLCHECK:
	{
		// X_READ_NIL as in the x86-64 and arm64 JITs (the interpreter throws X_WRITE_NIL)
		sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R0), REGA(A));
		auto &slow = NewSlowPath(i, i + 1, X_READ_NIL);
		Slow(slow, sljit_emit_cmp(cc, SLJIT_EQUAL, REG(SLJIT_R0), IMM(0)));
		break;
	}

	// Integer math. Shifts by a register: the count masked to 5 bits, as on x86-64 and arm64 (the C++ shift of the
	// interpreter is undefined there; mods are written against the desktop behaviour)
	case OP_SLL_RR: sljit_emit_op2(cc, SLJIT_MSHL, REGD(A), REGD(B), REGD(C)); break;
	case OP_SLL_RI: sljit_emit_op2(cc, SLJIT_SHL, REGD(A), REGD(B), IMM(C)); break;
	case OP_SLL_KR: sljit_emit_op2(cc, SLJIT_MSHL, REGD(A), IMM(konstd[B]), REGD(C)); break;
	case OP_SRL_RR: sljit_emit_op2(cc, SLJIT_MLSHR, REGD(A), REGD(B), REGD(C)); break;
	case OP_SRL_RI: sljit_emit_op2(cc, SLJIT_LSHR, REGD(A), REGD(B), IMM(C)); break;
	case OP_SRL_KR: sljit_emit_op2(cc, SLJIT_MLSHR, REGD(A), IMM(konstd[B]), REGD(C)); break;
	case OP_SRA_RR: sljit_emit_op2(cc, SLJIT_MASHR, REGD(A), REGD(B), REGD(C)); break;
	case OP_SRA_RI: sljit_emit_op2(cc, SLJIT_ASHR, REGD(A), REGD(B), IMM(C)); break;
	case OP_SRA_KR: sljit_emit_op2(cc, SLJIT_MASHR, REGD(A), IMM(konstd[B]), REGD(C)); break;
	case OP_ADD_RR: sljit_emit_op2(cc, SLJIT_ADD, REGD(A), REGD(B), REGD(C)); break;
	case OP_ADD_RK: sljit_emit_op2(cc, SLJIT_ADD, REGD(A), REGD(B), IMM(konstd[C])); break;
	case OP_ADDI:	sljit_emit_op2(cc, SLJIT_ADD, REGD(A), REGD(B), IMM(Cs)); break;
	case OP_SUB_RR: sljit_emit_op2(cc, SLJIT_SUB, REGD(A), REGD(B), REGD(C)); break;
	case OP_SUB_RK: sljit_emit_op2(cc, SLJIT_SUB, REGD(A), REGD(B), IMM(konstd[C])); break;
	case OP_SUB_KR: sljit_emit_op2(cc, SLJIT_SUB, REGD(A), IMM(konstd[B]), REGD(C)); break;
	case OP_MUL_RR: sljit_emit_op2(cc, SLJIT_MUL, REGD(A), REGD(B), REGD(C)); break;
	case OP_MUL_RK: sljit_emit_op2(cc, SLJIT_MUL, REGD(A), REGD(B), IMM(konstd[C])); break;
	case OP_AND_RR: sljit_emit_op2(cc, SLJIT_AND, REGD(A), REGD(B), REGD(C)); break;
	case OP_AND_RK: sljit_emit_op2(cc, SLJIT_AND, REGD(A), REGD(B), IMM(konstd[C])); break;
	case OP_OR_RR:	sljit_emit_op2(cc, SLJIT_OR, REGD(A), REGD(B), REGD(C)); break;
	case OP_OR_RK:	sljit_emit_op2(cc, SLJIT_OR, REGD(A), REGD(B), IMM(konstd[C])); break;
	case OP_XOR_RR: sljit_emit_op2(cc, SLJIT_XOR, REGD(A), REGD(B), REGD(C)); break;
	case OP_XOR_RK: sljit_emit_op2(cc, SLJIT_XOR, REGD(A), REGD(B), IMM(konstd[C])); break;
	case OP_NEG:	sljit_emit_op2(cc, SLJIT_SUB, REGD(A), IMM(0), REGD(B)); break;
	case OP_NOT:	sljit_emit_op2(cc, SLJIT_XOR, REGD(A), REGD(B), IMM(-1)); break;
	case OP_ABS:
	{
		sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R0), REGD(B));
		struct sljit_jump *positive = sljit_emit_cmp(cc, SLJIT_SIG_GREATER_EQUAL, REG(SLJIT_R0), IMM(0));
		sljit_emit_op2(cc, SLJIT_SUB, REG(SLJIT_R0), IMM(0), REG(SLJIT_R0));
		sljit_set_label(positive, sljit_emit_label(cc));
		sljit_emit_op1(cc, SLJIT_MOV, REGD(A), REG(SLJIT_R0));
		break;
	}
	case OP_MIN_RR: case OP_MIN_RK: case OP_MAX_RR: case OP_MAX_RK:
	case OP_MINU_RR: case OP_MINU_RK: case OP_MAXU_RR: case OP_MAXU_RK:
	{
		// b OP c ? b : c
		const bool isk = pc->op == OP_MIN_RK || pc->op == OP_MAX_RK || pc->op == OP_MINU_RK || pc->op == OP_MAXU_RK;
		sljit_s32 cond;
		switch (pc->op)
		{
		case OP_MIN_RR: case OP_MIN_RK:		cond = SLJIT_SIG_LESS; break;
		case OP_MAX_RR: case OP_MAX_RK:		cond = SLJIT_SIG_GREATER; break;
		case OP_MINU_RR: case OP_MINU_RK:	cond = SLJIT_LESS; break;
		default:							cond = SLJIT_GREATER; break;
		}
		sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R0), REGD(B));
		if (isk)
			sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R1), IMM(konstd[C]));
		else
			sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R1), REGD(C));
		struct sljit_jump *keepb = sljit_emit_cmp(cc, cond, REG(SLJIT_R0), REG(SLJIT_R1));
		sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R0), REG(SLJIT_R1));
		sljit_set_label(keepb, sljit_emit_label(cc));
		sljit_emit_op1(cc, SLJIT_MOV, REGD(A), REG(SLJIT_R0));
		break;
	}

	// Integer and pointer comparisons
	case OP_EQ_R:	EmitIntCompare(i, SLJIT_EQUAL, REGD(B), REGD(C)); break;
	case OP_EQ_K:	EmitIntCompare(i, SLJIT_EQUAL, REGD(B), IMM(konstd[C])); break;
	case OP_LT_RR:	EmitIntCompare(i, SLJIT_SIG_LESS, REGD(B), REGD(C)); break;
	case OP_LT_RK:	EmitIntCompare(i, SLJIT_SIG_LESS, REGD(B), IMM(konstd[C])); break;
	case OP_LT_KR:	EmitIntCompare(i, SLJIT_SIG_GREATER, REGD(C), IMM(konstd[B])); break;	// k < c is c > k
	case OP_LE_RR:	EmitIntCompare(i, SLJIT_SIG_LESS_EQUAL, REGD(B), REGD(C)); break;
	case OP_LE_RK:	EmitIntCompare(i, SLJIT_SIG_LESS_EQUAL, REGD(B), IMM(konstd[C])); break;
	case OP_LE_KR:	EmitIntCompare(i, SLJIT_SIG_GREATER_EQUAL, REGD(C), IMM(konstd[B])); break;
	case OP_LTU_RR:	EmitIntCompare(i, SLJIT_LESS, REGD(B), REGD(C)); break;
	case OP_LTU_RK:	EmitIntCompare(i, SLJIT_LESS, REGD(B), IMM(konstd[C])); break;
	case OP_LTU_KR:	EmitIntCompare(i, SLJIT_GREATER, REGD(C), IMM(konstd[B])); break;
	case OP_LEU_RR:	EmitIntCompare(i, SLJIT_LESS_EQUAL, REGD(B), REGD(C)); break;
	case OP_LEU_RK:	EmitIntCompare(i, SLJIT_LESS_EQUAL, REGD(B), IMM(konstd[C])); break;
	case OP_LEU_KR:	EmitIntCompare(i, SLJIT_GREATER_EQUAL, REGD(C), IMM(konstd[B])); break;
	case OP_EQA_R:	EmitIntCompare(i, SLJIT_EQUAL, REGA(B), REGA(C)); break;
	case OP_EQA_K:	EmitIntCompare(i, SLJIT_EQUAL, REGA(B), IMM(konsta[C].v)); break;

	// Pointer math
	case OP_ADDA_RR:
	case OP_ADDA_RK:
	{
		// a null pointer stays null
		sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R0), REGA(B));
		struct sljit_jump *isnull = sljit_emit_cmp(cc, SLJIT_EQUAL, REG(SLJIT_R0), IMM(0));
		if (pc->op == OP_ADDA_RR)
			sljit_emit_op2(cc, SLJIT_ADD, REG(SLJIT_R0), REG(SLJIT_R0), REGD(C));
		else
			sljit_emit_op2(cc, SLJIT_ADD, REG(SLJIT_R0), REG(SLJIT_R0), IMM(konstd[C]));
		sljit_set_label(isnull, sljit_emit_label(cc));
		sljit_emit_op1(cc, SLJIT_MOV, REGA(A), REG(SLJIT_R0));
		break;
	}
	case OP_SUBA:	sljit_emit_op2(cc, SLJIT_SUB, REGD(A), REGA(B), REGA(C)); break;

	// Float math
	case OP_ADDF_RR: sljit_emit_fop2(cc, SLJIT_ADD_F64, REGF(A), REGF(B), REGF(C)); break;
	case OP_ADDF_RK: sljit_emit_fop2(cc, SLJIT_ADD_F64, REGF(A), REGF(B), KF(C)); break;
	case OP_SUBF_RR: sljit_emit_fop2(cc, SLJIT_SUB_F64, REGF(A), REGF(B), REGF(C)); break;
	case OP_SUBF_RK: sljit_emit_fop2(cc, SLJIT_SUB_F64, REGF(A), REGF(B), KF(C)); break;
	case OP_SUBF_KR: sljit_emit_fop2(cc, SLJIT_SUB_F64, REGF(A), KF(B), REGF(C)); break;
	case OP_MULF_RR: sljit_emit_fop2(cc, SLJIT_MUL_F64, REGF(A), REGF(B), REGF(C)); break;
	case OP_MULF_RK: sljit_emit_fop2(cc, SLJIT_MUL_F64, REGF(A), REGF(B), KF(C)); break;
	case OP_DIVF_RR:
	{
		// division by 0: the interpreter throws X_DIVISION_BY_ZERO
		sljit_emit_fop1(cc, SLJIT_MOV_F64, REG(SLJIT_FR1), REGF(C));
		sljit_emit_fop1(cc, SLJIT_MOV_F64, REG(SLJIT_FR2), MEMABS(&JitZero));
		auto &slow = NewSlowPath(i, i + 1);
		Slow(slow, sljit_emit_fcmp(cc, SLJIT_ORDERED_EQUAL, REG(SLJIT_FR1), REG(SLJIT_FR2)));
		sljit_emit_fop2(cc, SLJIT_DIV_F64, REGF(A), REGF(B), REG(SLJIT_FR1));
		break;
	}
	case OP_DIVF_KR:
		// no check for 0, as in the x86-64 and arm64 JITs (the interpreter throws): mods are tested with those
		sljit_emit_fop2(cc, SLJIT_DIV_F64, REGF(A), KF(B), REGF(C));
		break;
	case OP_DIVF_RK:
		if (konstf[C] == 0.)
			EmitStep(i);	// (throws)
		else
			sljit_emit_fop2(cc, SLJIT_DIV_F64, REGF(A), REGF(B), KF(C));
		break;
	case OP_MINF_RR: case OP_MINF_RK: case OP_MAXF_RR: case OP_MAXF_RK:
	{
		// b < c ? b : c / b > c ? b : c (c when unordered)
		const bool ismin = pc->op == OP_MINF_RR || pc->op == OP_MINF_RK;
		const bool isk = pc->op == OP_MINF_RK || pc->op == OP_MAXF_RK;
		sljit_emit_fop1(cc, SLJIT_MOV_F64, REG(SLJIT_FR0), REGF(B));
		if (isk)
			sljit_emit_fop1(cc, SLJIT_MOV_F64, REG(SLJIT_FR1), KF(C));
		else
			sljit_emit_fop1(cc, SLJIT_MOV_F64, REG(SLJIT_FR1), REGF(C));
		struct sljit_jump *keepb = ismin
			? sljit_emit_fcmp(cc, SLJIT_ORDERED_LESS, REG(SLJIT_FR0), REG(SLJIT_FR1))
			: sljit_emit_fcmp(cc, SLJIT_ORDERED_GREATER, REG(SLJIT_FR0), REG(SLJIT_FR1));
		sljit_emit_fop1(cc, SLJIT_MOV_F64, REG(SLJIT_FR0), REG(SLJIT_FR1));
		sljit_set_label(keepb, sljit_emit_label(cc));
		sljit_emit_fop1(cc, SLJIT_MOV_F64, REGF(A), REG(SLJIT_FR0));
		break;
	}
	case OP_FLOP:
		if (C == FLOP_ABS)
			sljit_emit_fop1(cc, SLJIT_ABS_F64, REGF(A), REGF(B));
		else if (C == FLOP_NEG)
			sljit_emit_fop1(cc, SLJIT_NEG_F64, REGF(A), REGF(B));
		else
			EmitStep(i);
		break;

	// Float comparisons
	case OP_EQF_R:	EmitFloatCompare(i, 0, REGF(B), REGF(C)); break;
	case OP_EQF_K:	EmitFloatCompare(i, 0, REGF(B), KF(C)); break;
	case OP_LTF_RR:	EmitFloatCompare(i, 1, REGF(B), REGF(C)); break;
	case OP_LTF_RK:	EmitFloatCompare(i, 1, REGF(B), KF(C)); break;
	case OP_LTF_KR:	EmitFloatCompare(i, 1, KF(B), REGF(C)); break;
	case OP_LEF_RR:	EmitFloatCompare(i, 2, REGF(B), REGF(C)); break;
	case OP_LEF_RK:	EmitFloatCompare(i, 2, REGF(B), KF(C)); break;
	case OP_LEF_KR:	EmitFloatCompare(i, 2, KF(B), REGF(C)); break;

	// Vectors
	case OP_NEGV2: case OP_NEGV3: case OP_NEGV4:
	{
		const int n = pc->op == OP_NEGV2 ? 2 : pc->op == OP_NEGV3 ? 3 : 4;
		for (int k = 0; k < n; k++)
			sljit_emit_fop1(cc, SLJIT_NEG_F64, REGF(A + k), REGF(B + k));
		break;
	}
	case OP_ADDV2_RR: case OP_ADDV3_RR: case OP_ADDV4_RR:
	case OP_SUBV2_RR: case OP_SUBV3_RR: case OP_SUBV4_RR:
	{
		const int n = (pc->op == OP_ADDV2_RR || pc->op == OP_SUBV2_RR) ? 2 : (pc->op == OP_ADDV3_RR || pc->op == OP_SUBV3_RR) ? 3 : 4;
		const sljit_s32 fop = (pc->op == OP_ADDV2_RR || pc->op == OP_ADDV3_RR || pc->op == OP_ADDV4_RR) ? SLJIT_ADD_F64 : SLJIT_SUB_F64;
		// (element by element, as the interpreter: the same result where a overlaps b or c)
		for (int k = 0; k < n; k++)
			sljit_emit_fop2(cc, fop, REGF(A + k), REGF(B + k), REGF(C + k));
		break;
	}
	case OP_MULVF2_RR: case OP_MULVF2_RK: case OP_MULVF3_RR: case OP_MULVF3_RK: case OP_MULVF4_RR: case OP_MULVF4_RK:
	case OP_DIVVF2_RR: case OP_DIVVF2_RK: case OP_DIVVF3_RR: case OP_DIVVF3_RK: case OP_DIVVF4_RR: case OP_DIVVF4_RK:
	{
		int n;
		bool isk, ismul;
		switch (pc->op)
		{
		case OP_MULVF2_RR: n = 2; isk = false; ismul = true; break;
		case OP_MULVF2_RK: n = 2; isk = true; ismul = true; break;
		case OP_MULVF3_RR: n = 3; isk = false; ismul = true; break;
		case OP_MULVF3_RK: n = 3; isk = true; ismul = true; break;
		case OP_MULVF4_RR: n = 4; isk = false; ismul = true; break;
		case OP_MULVF4_RK: n = 4; isk = true; ismul = true; break;
		case OP_DIVVF2_RR: n = 2; isk = false; ismul = false; break;
		case OP_DIVVF2_RK: n = 2; isk = true; ismul = false; break;
		case OP_DIVVF3_RR: n = 3; isk = false; ismul = false; break;
		case OP_DIVVF3_RK: n = 3; isk = true; ismul = false; break;
		case OP_DIVVF4_RR: n = 4; isk = false; ismul = false; break;
		default:           n = 4; isk = true; ismul = false; break;
		}
		// fc first (a may be c)
		if (isk)
			sljit_emit_fop1(cc, SLJIT_MOV_F64, REG(SLJIT_FR4), KF(C));
		else
			sljit_emit_fop1(cc, SLJIT_MOV_F64, REG(SLJIT_FR4), REGF(C));
		for (int k = 0; k < n; k++)
			sljit_emit_fop2(cc, ismul ? SLJIT_MUL_F64 : SLJIT_DIV_F64, REGF(A + k), REGF(B + k), REG(SLJIT_FR4));
		break;
	}
	case OP_DOTV2_RR: case OP_DOTV3_RR: case OP_DOTV4_RR:
	{
		// ((b0 * c0 + b1 * c1) + b2 * c2) + b3 * c3, as the interpreter's expression
		const int n = pc->op == OP_DOTV2_RR ? 2 : pc->op == OP_DOTV3_RR ? 3 : 4;
		sljit_emit_fop2(cc, SLJIT_MUL_F64, REG(SLJIT_FR0), REGF(B), REGF(C));
		for (int k = 1; k < n; k++)
		{
			sljit_emit_fop2(cc, SLJIT_MUL_F64, REG(SLJIT_FR1), REGF(B + k), REGF(C + k));
			sljit_emit_fop2(cc, SLJIT_ADD_F64, REG(SLJIT_FR0), REG(SLJIT_FR0), REG(SLJIT_FR1));
		}
		sljit_emit_fop1(cc, SLJIT_MOV_F64, REGF(A), REG(SLJIT_FR0));
		break;
	}

	// Branches the interpreter runs (strings, vectors): it tells through f->PC where it went
	case OP_CMPS:
	case OP_EQV2_R: case OP_EQV2_K: case OP_EQV3_R: case OP_EQV3_K: case OP_EQV4_R: case OP_EQV4_K:
		EmitStepBranch(i);
		break;

	default:
		// Everything else: the interpreter, one instruction (none of them changes the flow)
		EmitStep(i);
		break;
	}
}

void *JitArm32Compiler::Compile()
{
	code = sfunc->Code;
	codeSize = sfunc->CodeSize;
	konstd = sfunc->KonstD;
	konstf = sfunc->KonstF;
	konsts = sfunc->KonstS;
	konsta = sfunc->KonstA;
	if (code == nullptr || codeSize <= 0)
		return nullptr;

	// The frame layout (VMFrame::GetParam .. GetExtra) is a constant of the function: the frame is 16 byte aligned
	offParam = ((int)sizeof(VMFrame) + 15) & ~15;
	offF = offParam + sfunc->MaxParam * (int)sizeof(VMValue);
	offS = offF + sfunc->NumRegF * (int)sizeof(double);
	offA = offS + sfunc->NumRegS * (int)sizeof(FString);
	offD = offA + sfunc->NumRegA * (int)sizeof(void *);
	offExtra = (offD + sfunc->NumRegD * (int)sizeof(int) + 15) & ~15;

	// A frame on the native stack: nothing to construct or destroy (as in the x86-64 and arm64 JITs) and not too big
	simpleFrame = sfunc->SpecialInits.Size() == 0 && sfunc->NumRegS == 0 && sfunc->ExtraSpace == 0 &&
		sfunc->StackSize <= MaxSimpleFrame && (sfunc->NumArgs == 0 || sfunc->RegTypes != nullptr);
	for (int k = 0; simpleFrame && k < sfunc->NumArgs; k++)
		if (sfunc->RegTypes[k] == REGT_STRING)
			simpleFrame = false;

	cc = sljit_create_compiler(nullptr);
	if (cc == nullptr)
		return nullptr;

	// int code(VMValue *params, VMReturn *ret, int numret): params, ret, numret in S0, S1, S2, then the frame in S0;
	// R0-R4 and FR0-FR4 scratch
	const int localSize = LocalFrame + (simpleFrame ? ((sfunc->StackSize + 15) & ~15) + 16 : 0);
	sljit_emit_enter(cc, 0, SLJIT_ARGS3(W, P, P, W), 5 | SLJIT_ENTER_FLOAT(5), 3, localSize);
	EmitPrologue();

	labels.assign(codeSize + 1, nullptr);
	for (int i = 0; i < codeSize && !failed; )
	{
		labels[i] = sljit_emit_label(cc);
		current = i;
		int next;
		EmitInstruction(i, next);
		if (!failed && sljit_get_compiler_error(cc) != SLJIT_SUCCESS)
			Fail("sljit error", i);
		i = next;
	}
	// (the code ends with a final RET; past it nothing returns a value)
	labels[codeSize] = sljit_emit_label(cc);
	EmitReturn(IMM(0));

	// The instructions' slow paths: the interpreter runs them (and throws), resuming after them if it did not
	for (auto &path : slowPaths)
	{
		struct sljit_label *start = sljit_emit_label(cc);
		for (auto jump : path.from)
			sljit_set_label(jump, start);
		if (path.throwReason >= 0)
		{
			EmitThrow(path.op, path.throwReason);
			continue;
		}
		if (path.throwReason == -2)
		{
			// a call that failed (its exception is kept): the line of the call, then the error exit
			sljit_emit_op1(cc, SLJIT_MOV, MEMB(SLJIT_S0, myoffsetof(VMFrame, PC)), IMM(&code[path.op]));
			Error(sljit_emit_jump(cc, SLJIT_JUMP));
			continue;
		}
		EmitStep(path.op);
		JumpTo(sljit_emit_jump(cc, SLJIT_JUMP), path.resume);
	}

	// The error exit: an exception is kept aside; a VM abort gets the line of f->PC, then -1
	struct sljit_label *errorExit = sljit_emit_label(cc);
	sljit_emit_op1(cc, SLJIT_MOV, REG(SLJIT_R0), REG(SLJIT_S0));
	sljit_emit_icall(cc, SLJIT_CALL, SLJIT_ARGS1V(P), IMM(SLJIT_FUNC_ADDR(JitArm32Failed)));
	EmitReturn(IMM(-1));
	for (auto jump : errorJumps)
		sljit_set_label(jump, errorExit);

	for (auto &p : pending)
	{
		if (p.target < 0 || p.target > codeSize || labels[p.target] == nullptr)
		{
			// a jump into the middle of something (RESULTs, an IJMP table): leave it to the interpreter
			Fail(FStringf("jump to %d", p.target).GetChars(), p.from);
			break;
		}
		sljit_set_label(p.jump, labels[p.target]);
	}

	if (!failed && sljit_get_compiler_error(cc) != SLJIT_SUCCESS)
		Fail(FStringf("sljit error %d", sljit_get_compiler_error(cc)).GetChars(), -1);
	if (failed)
		return nullptr;

	void *result = sljit_generate_code(cc, 0, nullptr);
	if (result == nullptr)
		Fail(FStringf("sljit_generate_code error %d", sljit_get_compiler_error(cc)).GetChars(), -1);
	if (result == nullptr && JitBlocks.Size() > 0)
		UZDoomSljitUpdateWXFlags(JitBlocks.Last(), JitBlocks.Last() + JitBlockSizes.Last(), 1);	// (a failed generate leaves it writable)
	return result;
}

JitFuncPtr JitCompile(VMScriptFunction *sfunc)
{
	JitArm32Compiler compiler(sfunc);
	void *code = compiler.Compile();
	if (code == nullptr)
	{
		Printf(TEXTCOLOR_ORANGE "%s: Unexpected JIT error (%s), the function runs in the interpreter\n", sfunc->PrintableName, compiler.failReason.GetChars());
		return nullptr;
	}
	// JIT and interpreter code call JitCall (no exceptions: -1); C++ code calls ScriptCall
	sfunc->JitArm32Code = code;
	sfunc->JitCall = &JitArm32Entry;
	return &JitScriptCall;
}

void JitDumpLog(FILE *file, VMScriptFunction *sfunc)
{
	FString s;
	s.Format("%s: compiled by the 32-bit ARM JIT (sljit), no listing\n", sfunc->PrintableName);
	fwrite(s.GetChars(), s.Len(), 1, file);
}
