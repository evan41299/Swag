#pragma once

#include "SwagPlatform.h"
#include "SwagCompiler.h"

/**
 * What the VM needs from the game. Implemented by USwagScriptSubsystem.
 * Only the first four are required; the rest have defaults, so a game that names every device keeps working.
 */
class ISwagHost
{
public:
	virtual ~ISwagHost() = default;
	virtual bool CallMethod(FName Device, FName Method, TConstArrayView<FSwagValue> Args, FSwagValue& OutResult, FString& OutError) = 0;
	/** Is this device still in the room? (find(), isValid) */
	virtual bool IsDeviceAlive(FName Device) const = 0;
	virtual void Print(const FString& Text) = 0;
	/** The program stops after this; Error.Message includes the call stack. */
	virtual void RuntimeError(const FSwagDiagnostic& Error) = 0;

	// ---- handle devices (FSwagValue::MakeHandle): things the game knows by number, like entities ----

	/** Handle.Method(Args): a built-in function, or a function of the script running on it (FSwagRunner::Call). */
	virtual bool CallHandle(uint64 Handle, FName Method, TConstArrayView<FSwagValue> Args, FSwagValue& OutResult, FString& OutError)
	{
		OutError = TEXT("This game has no devices like that");
		return false;
	}
	/** Is it still there? A handle that isn't counts as missing for ?. ?? and isValid. */
	virtual bool IsHandleAlive(uint64 Handle) const { return false; }
	/** How it prints (`print other`). */
	virtual FString DescribeHandle(uint64 Handle) const { return FString::Printf(TEXT("#%016llx"), static_cast<unsigned long long>(Handle)); }

	/** `find "name"`: the device with that name, or null. The default looks for a named device. */
	virtual FSwagValue FindDevice(const FString& Name) { return IsDeviceAlive(FName(*Name)) ? FSwagValue::MakeDevice(FName(*Name)) : FSwagValue(); }

	/**
	 * `emit opened(by)` in a program whose `me` is Device: start every program's `when <device>.opened` handlers
	 * (FSwagRunner::Emit on each listener). Args are only valid during the call.
	 */
	virtual bool EmitEvent(const FSwagValue& Device, FName Event, TConstArrayView<FSwagValue> Args, FString& OutError)
	{
		OutError = TEXT("This game doesn't let scripts announce events");
		return false;
	}
	/** Is Device of Type? A handler parameter with a type (`when me.enter(Player p)`) only runs for those. */
	virtual bool IsDeviceOfType(const FSwagValue& Device, FName Type) const { return true; }
};

/** The in-game PC's hardware, as seen by scripts. */
struct FSwagRunnerLimits
{
	int32 MaxCallDepth = 200;         // calls inside calls before "too much recursion"
	int32 MaxHeapCells = 64 * 1024;   // RAM: arrays plus their items
	int32 MaxScriptCalls = 16;        // programs calling programs (a lever calls a door that calls...) before it's refused
	int32 CallBudget = 10000;         // instructions for a Call made from outside any running program
};

/** Where one fiber is: for the running-line highlight and the debugger. */
struct FSwagFiberLine
{
	int32 Line = 0;        // the source line it's on (while waiting: the wait's own line)
	bool bWaiting = false; // paused in wait / await, not just out of this frame's budget
	bool bMain = false;    // the top-level code (else a handler)
};

/**
 * A fiber's value stack: TArray's interface for the handful of calls the VM makes, but every one inlined and
 * nothing checked that the compiler already guarantees. Slots past Num() are raw memory, not values.
 *
 * LEARN: values are bitwise-relocatable (moving the 16 bytes elsewhere is a valid move, nothing points back at
 * them), so growing is one memcpy, not a loop of move-constructs and destructs.
 */
class SWAGSCRIPTCORE_API FSwagStack
{
public:
	FSwagStack() = default;
	FSwagStack(const FSwagStack&) = delete;
	FSwagStack& operator=(const FSwagStack&) = delete;
	FSwagStack(FSwagStack&& Other) noexcept : Data(Other.Data), Count(Other.Count), Max(Other.Max) { Other.Data = nullptr; Other.Count = Other.Max = 0; }
	FSwagStack& operator=(FSwagStack&& Other) noexcept
	{
		if (this != &Other)
		{
			Free();
			Data = Other.Data; Count = Other.Count; Max = Other.Max;
			Other.Data = nullptr; Other.Count = Other.Max = 0;
		}
		return *this;
	}
	~FSwagStack() { Free(); }

	int32 Num() const { return Count; }
	FSwagValue* GetData() { return Data; }
	const FSwagValue* GetData() const { return Data; }
	FSwagValue& operator[](int32 i) { return Data[i]; }
	const FSwagValue& operator[](int32 i) const { return Data[i]; }
	FSwagValue& Last() { return Data[Count - 1]; }
	const FSwagValue& Last() const { return Data[Count - 1]; }
	const FSwagValue* begin() const { return Data; }
	const FSwagValue* end() const { return Data + Count; }

	FORCEINLINE void Push(FSwagValue&& V)
	{
		if (Count == Max) Grow();
		new (Data + Count++) FSwagValue(MoveTemp(V));
	}
	FORCEINLINE void Push(const FSwagValue& V)
	{
		if (Count == Max) { FSwagValue Copy(V); Grow(); new (Data + Count++) FSwagValue(MoveTemp(Copy)); return; } // V may live in Data
		new (Data + Count++) FSwagValue(V);
	}
	/** Drops the top value without destroying it: only for values known not to be strings (ints, floats, bools). */
	void PopTrivial() { --Count; }
	FORCEINLINE FSwagValue Pop(EAllowShrinking = EAllowShrinking::No)
	{
		FSwagValue V(MoveTemp(Data[--Count])); // leaves the slot null: nothing left to destroy
		return V;
	}
	/** Shrinks (destroying what's dropped) or grows (with nulls). */
	void SetNum(int32 N, EAllowShrinking = EAllowShrinking::No)
	{
		while (Count > N) Data[--Count].~FSwagValue();
		if (Count < N)
		{
			while (Max < N) Grow();
			FMemory::Memzero(Data + Count, sizeof(FSwagValue) * (N - Count)); // all-zero bytes is a null value
			Count = N;
		}
	}

private:
	void Grow();
	void Free();

	FSwagValue* Data = nullptr;
	int32 Count = 0;
	int32 Max = 0;
};

/** What a program is given when it starts. */
struct FSwagRunInputs
{
	TArray<FSwagValue> Args; // one per FSwagProgram::Args, from SwagArgs::Bind; missing or null = that arg's default
	FSwagValue Me;           // `me`: who cast this program (a .spell file), else null
};

namespace SwagArgs
{
	/**
	 * Words from a command line -> a value for every arg of Program (defaults for the ones not given).
	 *   run lamptest 5 red          words fill args in the order they're declared
	 *   run lamptest color=red      name=value sets one by name (any order, mixed with plain words)
	 * Each word is converted to its arg's type: "5" for an int, "2.5" float, "yes"/"no" bool, "red" or "#ff0000" color.
	 * False, with a message a player can read, for too many words, the same arg twice, or a word of the wrong type.
	 */
	SWAGSCRIPTCORE_API bool Bind(const FSwagProgram& Program, TConstArrayView<FString> Words, TArray<FSwagValue>& OutValues, FString& OutError);

	/** "brightness: int = 0, color: color = red" - for help text. Empty if the program takes no args. */
	SWAGSCRIPTCORE_API FString Usage(const FSwagProgram& Program);

	/** One typed word -> a value: "5" as Int, "2.5" Float, "yes" Bool, "red"/"#ff8800" Color, anything as String. */
	SWAGSCRIPTCORE_API bool ParseWord(const FString& Word, FSwagValue::EType Type, FSwagValue& OutValue);

	/** What ParseWord wants, for messages: "a whole number, like 5". */
	SWAGSCRIPTCORE_API const TCHAR* TypeHint(FSwagValue::EType Type);
}

/**
 * Building arrays and maps inside a host call (ISwagHost::CallMethod), so a device function can hand a
 * script a collection: `foreach p in world.players`. They go on the calling program's heap and stay alive
 * until the call returns - after that, only if the script holds on to them (the result, a field...).
 * Outside a host call they return null.
 */
namespace SwagHeap
{
	SWAGSCRIPTCORE_API bool InHostCall();
	SWAGSCRIPTCORE_API FSwagValue NewArray(TArray<FSwagValue> Items);
	/** Keys and values alternate: k, v, k, v... Keys must be SwagMap::IsKey; null values are skipped; a repeated key: the last wins. */
	SWAGSCRIPTCORE_API FSwagValue NewMap(TArray<FSwagValue> Pairs = TArray<FSwagValue>());
}

/**
 * Runs one program: a main fiber, plus one fiber per triggered `when` handler.
 * Single-threaded and cooperative: fibers switch only at wait / await / the end of the frame's instruction
 * budget, so code between two waits is never interrupted by another fiber.
 */
class SWAGSCRIPTCORE_API FSwagRunner
{
public:
	/** Inputs: its args and `me`, in place before the first line runs. */
	explicit FSwagRunner(TSharedRef<const FSwagProgram> InProgram, const FSwagRunnerLimits& InLimits = FSwagRunnerLimits(),
		const FSwagRunInputs& Inputs = FSwagRunInputs());
	~FSwagRunner();

	// Owns the heap (unique pointers), so it can't be copied. Spelling this out matters on Windows:
	// an exported (DLL) class otherwise gets copy operations generated, which fails to compile.
	FSwagRunner(const FSwagRunner&) = delete;
	FSwagRunner& operator=(const FSwagRunner&) = delete;

	/**
	 * Runs one frame: up to Budget instructions shared fairly between all fibers. `on begin` handlers start once
	 * the main code has finished (the first frame, unless it loops or waits); `when tick` handlers every frame after.
	 */
	void Tick(double DeltaSeconds, int32 Budget, ISwagHost& Host);

	/** Starts `when Device.Event` handlers and wakes fibers waiting in `await Device.Event`. Safe to call from inside a host call. */
	void Emit(FName Device, FName Event);

	/**
	 * The same for any device (named or a handle), with the event's values: a handler declared with parameters
	 * (`when me.hit(other)`) gets the first ones in order. A parameter with a device type (`Player p`) is a filter:
	 * the handler only runs when Host.IsDeviceOfType says the value is one. Values from another program's heap
	 * (arrays, maps) are copied onto this one's.
	 */
	void Emit(const FSwagValue& Device, FName Event, TConstArrayView<FSwagValue> Args, ISwagHost& Host);

	/**
	 * Runs an exported function to the end, now: another program calling `door.open(who)`. It gets a fresh call
	 * stack and shares this program's globals; `me` is this program's. While another program is running (its host
	 * call is what led here), the instructions come out of that program's budget and its calls count toward
	 * MaxScriptCalls; otherwise the call gets Limits.CallBudget. The result is copied onto the calling program's
	 * heap. False, Error set, if there's no such function, it's async or waits, it runs out of instructions, or it
	 * fails - its error then carries its own call stack, and this program keeps running.
	 */
	bool Call(FName Function, TConstArrayView<FSwagValue> Args, FSwagValue& OutResult, FString& OutError, ISwagHost& Host);
	const FSwagProgram& GetProgram() const { return *Program; }

	/** The devices `when <variable>.Event` handlers listen to right now (their variables' current values). */
	void ListenedDevices(FName Event, TArray<FSwagValue>& Out) const;

	/**
	 * Gives a running program's arg a new value now (live tuning, e.g. an editor's inspector during play).
	 * Value must already be the arg's type (Default's); a host converts its own values, SwagArgs converts words.
	 * False, changing nothing, if there's no such arg or the type differs.
	 */
	bool SetArg(FName Name, const FSwagValue& Value);

	bool HasFailed() const { return bFailed; }
	int32 NumFibers() const { return Fibers.Num() + Pending.Num(); }

	/**
	 * Can something still start code in this program, even with no fiber running right now? True with any
	 * `when tick` or `when device.event`: those start fresh fibers later. A program with only top-level
	 * code and `on begin` is finished once its fibers are; one that listens never finishes on its own.
	 */
	bool IsListening() const;
	int32 InstructionsLastTick() const { return UsedLastTick; }

	// ---- debugging ---------------------------------------------------------------------------------------
	// LEARN: every instruction carries the source line it came from (FSwagInstr::Line), so "where is the program"
	// is just each fiber's next instruction. That's all a running-line highlight or a debugger needs.

	/** One entry per live fiber, in start order (the main code first while it runs). */
	void GetActiveLines(TArray<FSwagFiberLine>& Out) const;

	/** Slow motion / stepping: each fiber runs at most one source line per Tick. Off = normal speed. */
	void SetStepLines(bool bOn) { bStepLines = bOn; }
	bool IsSteppingLines() const { return bStepLines; }
	int32 HeapCellsInUse() const { return HeapCells; }

	/** SwagHeap's allocator: pinned until the host call returns; null when the heap is full (the call then fails with "Out of memory"). */
	FSwagArray* HostAlloc(TArray<FSwagValue>&& Items);

private:
	struct FHostResult
	{
		bool bOk;
		int32 Budget; // what's left of the caller's budget (a call into another program spends it)
	};
	/** Device.Method through the host (CallMethod or CallHandle), with this runner as SwagHeap's target; false (Error set) on failure. */
	FHostResult CallHost(ISwagHost& Host, const FSwagValue& Device, FName Method, TConstArrayView<FSwagValue> Args, FSwagValue& Out, FString& Error, int32 Budget);
	/** A value made by another runner, made safe to keep here: arrays and maps are copied onto this heap. False (Error set) if it can't be. */
	bool Import(const FSwagValue& In, FSwagValue& Out, FString& Error, int32 Depth = 0);
	/** Null, or a handle device the host says is gone: what ?. and ?? skip. */
	static bool Missing(const FSwagValue& V, ISwagHost& Host) { return V.IsNull() || (V.IsHandle() && !Host.IsHandleAlive(V.Bits)); }
	struct FFrame
	{
		int32 ReturnPc;
		int32 Base;
		int32 StackTop; // the caller's stack size, restored on return (dropping the callee's registers)
	};

	struct FFiber
	{
		int32 Pc = 0;
		int32 Base = 0;            // stack index of the current call's register 0
		double WakeAt = 0.0;
		bool bDone = false;
		bool bAwaiting = false;    // paused in `await` until AwaitDevice emits AwaitEvent
		bool bCall = false;        // running a Call for another program: errors go back to it instead of stopping this one
		FSwagValue AwaitDevice;    // null: the computer's own event (await tick)
		FName AwaitEvent;
		FSwagValue Result;         // bCall: what the function returned
		FString Error;             // bCall: why it failed (empty if it didn't)
		int32 Handler = INDEX_NONE; // which `when` started this fiber (a tick handler still running isn't started again)
		FSwagStack Stack;          // every call's registers, back to back
		TArray<FFrame> Frames;     // callers to return to
	};

	void StartSystemHandlers(FName Event);
	/** A new fiber for Handlers[Index], with its registers ready. Added to Pending. */
	FFiber& StartHandler(int32 Index);
	/** Merges Pending, then shares Remaining fairly between the ready fibers. */
	void RunFibers(int32& Remaining, ISwagHost& Host);
	static FString NoFieldMessage(const FSwagStructType& Type, FName Field);
	void Execute(FFiber& F, int32& Budget, ISwagHost& Host);
	/** The instruction loop; returns the budget left. bStep: stop after one source line (SetStepLines). */
	template <bool bStep> int32 Run(FFiber& F, int32 Budget, ISwagHost& Host);
	bool Builtin(FFiber& F, const FSwagInstr& I, ISwagHost& Host);
	/** abs, min, max, clamp, round, floor, ceil, sqrt, pow, lerp. False (after Fail) on bad input. */
	bool MathBuiltin(ESwagBuiltin Which, const TCHAR* Name, TConstArrayView<FSwagValue> Args, FSwagValue& Result, FString& OutError) const;
	void Fail(FFiber& F, const FSwagInstr& I, const FString& Message, ISwagHost& Host);
	/** Out = A op B through Arithmetic (mixed types, strings, division). False after Fail. */
	bool GeneralMath(FFiber& F, const FSwagInstr& I, ESwagOp Op, const FSwagValue& A, const FSwagValue& B, FSwagValue& Out, ISwagHost& Host);
	/** A op B for Op in Eq..Ge. False after Fail (comparing things that can't be ordered). */
	bool Compare(FFiber& F, const FSwagInstr& I, ESwagOp Op, const FSwagValue& A, const FSwagValue& B, bool& bOutTrue, ISwagHost& Host);
	FString StackTrace(const FFiber& F) const;
	const FString& RegionAt(int32 Pc) const;
	FSwagArray* NewArray(TArray<FSwagValue>&& Items, FFiber& F, const FSwagInstr& I, ISwagHost& Host);
	void CollectGarbage(const TArray<FSwagValue>* ExtraRoots = nullptr);
	/** Counts Cells more heap values (collecting first if needed); false (and the fiber fails) when there's no room. */
	bool Reserve(int32 Cells, FFiber& F, const FSwagInstr& I, ISwagHost& Host);
	bool MapKeyOk(const FSwagValue& Key, FFiber& F, const FSwagInstr& I, ISwagHost& Host);
	static void MapColumn(const FSwagArray& Map, int32 Column, TArray<FSwagValue>& Out); // 0: keys, 1: values

	TSharedRef<const FSwagProgram> Program;
	FSwagRunnerLimits Limits;
	TArray<FSwagValue> Globals;
	FSwagValue Me;                           // `me` for the whole program (FSwagRunInputs)
	TArray<FFiber> Fibers;
	TArray<FFiber> Pending;                  // spawned mid-tick; merged next tick so Fibers never reallocates under a running fiber
	TArray<FFiber*> CallFibers;              // Calls in progress (fibers on the C++ stack): roots for the collector
	TArray<TUniquePtr<FSwagArray>> Heap;     // every array; unreachable ones are freed between ticks
	int32 HeapCells = 0;
	TArray<FSwagValue> HostPins;             // collections a host call made: roots until it returns
	bool bHostOutOfMemory = false;
	double Now = 0.0;
	double LastDelta = 0.0;
	int64 Frame = 0;
	int32 RoundRobin = 0;
	int32 UsedLastTick = 0;
	bool bStepLines = false;                 // SetStepLines
	bool bBegun = false;                     // `on begin` has started (after the main code finished)
	bool bFailed = false;
};
