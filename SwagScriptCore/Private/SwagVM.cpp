#include "SwagVM.h"

namespace
{
using EType = FSwagValue::EType;

const TCHAR* OpSymbol(ESwagOp Op)
{
	switch (Op)
	{
	case ESwagOp::Add: return TEXT("+");  case ESwagOp::Sub: return TEXT("-");
	case ESwagOp::Mul: return TEXT("*");  case ESwagOp::Div: return TEXT("/");
	case ESwagOp::Mod: return TEXT("%");  case ESwagOp::Lt:  return TEXT("<");
	case ESwagOp::Le:  return TEXT("<="); case ESwagOp::Gt:  return TEXT(">");
	default:           return TEXT(">=");
	}
}

/** + - * on two ints, wrapping on overflow like the general path. */
int64 IntMath(ESwagOp Op, int64 A, int64 B)
{
	const uint64 X = static_cast<uint64>(A), Y = static_cast<uint64>(B);
	return static_cast<int64>(Op == ESwagOp::Add ? X + Y : Op == ESwagOp::Sub ? X - Y : X * Y);
}

/** int op int stays int (wrapping on overflow, like C++); anything with a float becomes float. */
bool Arithmetic(ESwagOp Op, const FSwagValue& A, const FSwagValue& B, FSwagValue& Out, FString& Error)
{
	if (Op == ESwagOp::Add && (A.Type == EType::String || B.Type == EType::String))
	{
		Out = FSwagValue::MakeString(A.ToString() + B.ToString());
		return true;
	}
	if (!A.IsNumber() || !B.IsNumber())
	{
		Error = FString::Printf(TEXT("'%s' needs two numbers, but got %s and %s"), OpSymbol(Op), A.TypeName(), B.TypeName());
		return false;
	}

	if (A.Type == EType::Int && B.Type == EType::Int)
	{
		const uint64 X = static_cast<uint64>(A.I);
		const uint64 Y = static_cast<uint64>(B.I);
		const int64 Lowest = TNumericLimits<int64>::Lowest();
		switch (Op)
		{
		case ESwagOp::Add: Out = FSwagValue::MakeInt(static_cast<int64>(X + Y)); return true;
		case ESwagOp::Sub: Out = FSwagValue::MakeInt(static_cast<int64>(X - Y)); return true;
		case ESwagOp::Mul: Out = FSwagValue::MakeInt(static_cast<int64>(X * Y)); return true;
		case ESwagOp::Div:
		case ESwagOp::Mod:
			if (B.I == 0)
			{
				Error = TEXT("Can't divide by zero");
				return false;
			}
			if (A.I == Lowest && B.I == -1) Out = FSwagValue::MakeInt(Op == ESwagOp::Div ? Lowest : 0); // the one overflowing case
			else Out = FSwagValue::MakeInt(Op == ESwagOp::Div ? A.I / B.I : A.I % B.I);
			return true;
		case ESwagOp::Lt: Out = FSwagValue::MakeBool(A.I < B.I);  return true;
		case ESwagOp::Le: Out = FSwagValue::MakeBool(A.I <= B.I); return true;
		case ESwagOp::Gt: Out = FSwagValue::MakeBool(A.I > B.I);  return true;
		case ESwagOp::Ge: Out = FSwagValue::MakeBool(A.I >= B.I); return true;
		default: break;
		}
	}

	const double X = A.AsDouble();
	const double Y = B.AsDouble();
	switch (Op)
	{
	case ESwagOp::Add: Out = FSwagValue::MakeFloat(X + Y); return true;
	case ESwagOp::Sub: Out = FSwagValue::MakeFloat(X - Y); return true;
	case ESwagOp::Mul: Out = FSwagValue::MakeFloat(X * Y); return true;
	case ESwagOp::Div:
	case ESwagOp::Mod:
		if (Y == 0.0)
		{
			Error = TEXT("Can't divide by zero");
			return false;
		}
		Out = FSwagValue::MakeFloat(Op == ESwagOp::Div ? X / Y : FMath::Fmod(X, Y));
		return true;
	case ESwagOp::Lt: Out = FSwagValue::MakeBool(X < Y);  return true;
	case ESwagOp::Le: Out = FSwagValue::MakeBool(X <= Y); return true;
	case ESwagOp::Gt: Out = FSwagValue::MakeBool(X > Y);  return true;
	case ESwagOp::Ge: Out = FSwagValue::MakeBool(X >= Y); return true;
	default:
		Error = TEXT("Unknown operator");
		return false;
	}
}

/**
 * The chain of programs calling programs on this thread (FSwagRunner::Call): the instruction budget they share and
 * how deep it goes. Active while a running program's host call is in progress, so a Call made from there knows it
 * is spending that program's instructions.
 */
struct FCallChain
{
	int32 Budget = 0;
	int32 Depth = 0;
	bool bActive = false;
};
thread_local FCallChain GChain;

thread_local ISwagHost* GDescribeHost = nullptr; // SwagHandles::Describe asks it while a runner works
thread_local FSwagRunner* GHostRunner = nullptr;  // whose host call is running on this thread (SwagHeap, Call's result)

/** Puts Host in GDescribeHost for a scope (nests). */
struct FDescribeScope
{
	ISwagHost* Previous;
	explicit FDescribeScope(ISwagHost& Host) : Previous(GDescribeHost) { GDescribeHost = &Host; }
	~FDescribeScope() { GDescribeHost = Previous; }
	FDescribeScope(const FDescribeScope&) = delete;
	FDescribeScope& operator=(const FDescribeScope&) = delete;
};

FString NotABool(const FSwagValue& V)
{
	if (V.IsNumber()) return FString::Printf(TEXT("Conditions must be true or false, but this is %s - compare it, like: x > 0"), *V.Described());
	if (V.IsNull()) return TEXT("Conditions must be true or false, but this is null - to check for null use: x != null");
	return FString::Printf(TEXT("Conditions must be true or false, but this is %s"), *V.Described());
}
}

FString SwagHandles::Describe(uint64 Handle)
{
	return GDescribeHost ? GDescribeHost->DescribeHandle(Handle) : FString::Printf(TEXT("#%016llx"), static_cast<unsigned long long>(Handle));
}

FSwagRunner::~FSwagRunner() = default;

FSwagRunner::FSwagRunner(TSharedRef<const FSwagProgram> InProgram, const FSwagRunnerLimits& InLimits, const FSwagRunInputs& Inputs)
	: Program(MoveTemp(InProgram))
	, Limits(InLimits)
	, Me(Inputs.Me)
{
	Globals.SetNum(Program->Globals.Num());

	// Args are globals with their value already in place when the first line runs (the arg line itself emits no code)
	for (int32 i = 0; i < Program->Args.Num(); ++i)
	{
		const FSwagArgSpec& Arg = Program->Args[i];
		const bool bGiven = i < Inputs.Args.Num() && !Inputs.Args[i].IsNull();
		Globals[Arg.Global] = bGiven ? Inputs.Args[i] : Arg.Default;
	}
	FFiber& Main = Fibers.AddDefaulted_GetRef(); // main fiber, pc 0
	Main.Stack.SetNum(Program->MainFrameSize);
}

bool FSwagRunner::SetArg(FName Name, const FSwagValue& Value)
{
	for (const FSwagArgSpec& Arg : Program->Args)
	{
		if (Arg.Name != Name) continue;
		const bool bDevice = Arg.Type == FSwagValue::EType::Device;
		if (bDevice ? !(Value.IsNull() || Value.Type == FSwagValue::EType::Device) : Value.Type != Arg.Type) return false;
		Globals[Arg.Global] = Value;
		return true;
	}
	return false;
}

FSwagRunner::FFiber& FSwagRunner::StartHandler(int32 Index)
{
	const FSwagHandler& H = Program->Handlers[Index];
	FFiber& New = Pending.AddDefaulted_GetRef();
	New.Pc = H.Entry;
	New.Handler = Index;
	New.Stack.SetNum(FMath::Max(H.FrameSize, H.Arity)); // its registers, all null (parameters filled in by Emit)
	return New;
}

void FSwagRunner::Emit(FName Device, FName Event)
{
	struct FQuiet final : ISwagHost // no values come with this kind of event, so nothing is asked of a host
	{
		bool CallMethod(FName, FName, TConstArrayView<FSwagValue>, FSwagValue&, FString&) override { return false; }
		bool IsDeviceAlive(FName) const override { return false; }
		void Print(const FString&) override {}
		void RuntimeError(const FSwagDiagnostic&) override {}
	} Quiet;
	Emit(FSwagValue::MakeDevice(Device), Event, TConstArrayView<FSwagValue>(nullptr, 0), Quiet);
}

void FSwagRunner::Emit(const FSwagValue& Device, FName Event, TConstArrayView<FSwagValue> Args, ISwagHost& Host)
{
	const FDescribeScope Describing(Host);
	const bool bIsMe = Me.Type == FSwagValue::EType::Device && Me.Equals(Device);
	const FName DeviceName = Device.GetName(); // None for a handle
	for (int32 i = 0; i < Program->Handlers.Num(); ++i)
	{
		const FSwagHandler& H = Program->Handlers[i];
		if (H.Event != Event || H.Device.IsNone()) continue; // the computer's own events start in Tick
		const bool bMatch = H.Global != INDEX_NONE ? Globals[H.Global].Type == FSwagValue::EType::Device && Globals[H.Global].Equals(Device)
			: H.Device == SwagEvents::MeDevice ? bIsMe
			: !DeviceName.IsNone() && H.Device == DeviceName;
		if (!bMatch) continue;

		// Typed parameters are filters: `when me.enter(Player p)` only for players (a value the event didn't give isn't one)
		const int32 Given = FMath::Min(H.Arity, Args.Num());
		bool bPass = true;
		for (int32 p = 0; p < H.Filters.Num() && bPass; ++p)
		{
			if (!H.Filters[p].IsNone()) bPass = p < Given && Args[p].Type == FSwagValue::EType::Device && Host.IsDeviceOfType(Args[p], H.Filters[p]);
		}
		if (!bPass) continue;

		TArray<FSwagValue> Values; // onto this heap first: StartHandler may move Pending, and Args may live on another runner's heap
		for (int32 p = 0; p < Given; ++p)
		{
			FSwagValue Value;
			FString Error;
			if (!Import(Args[p], Value, Error))
			{
				Host.RuntimeError({ { 0, 0, 0 }, FString::Printf(TEXT("when %s.%s: %s"), *H.Device.ToString(), *Event.ToString(), *Error) });
				bPass = false;
				break;
			}
			Values.Add(MoveTemp(Value));
		}
		if (!bPass) continue;
		FFiber& New = StartHandler(i);
		for (int32 p = 0; p < Values.Num(); ++p) New.Stack[p] = MoveTemp(Values[p]);
	}
	auto Wake = [&](FFiber& F)
	{
		if (F.bAwaiting && F.AwaitEvent == Event && F.AwaitDevice.Type == FSwagValue::EType::Device && F.AwaitDevice.Equals(Device))
		{
			F.bAwaiting = false;
			F.WakeAt = 0.0;
		}
	};
	for (FFiber& F : Fibers) Wake(F);
	for (FFiber& F : Pending) Wake(F);
}

bool FSwagRunner::Call(FName Function, TConstArrayView<FSwagValue> Args, FSwagValue& OutResult, FString& OutError, ISwagHost& Host)
{
	const FDescribeScope Describing(Host);
	const int32 Index = Program->FindExport(Function);
	if (Index == INDEX_NONE) { OutError = FString::Printf(TEXT("There's no function called '%s' to call"), *Function.ToString()); return false; }
	const FSwagFunction& Fn = Program->Functions[Index];
	if (bFailed) { OutError = FString::Printf(TEXT("Can't call %s(): that script stopped with an error"), *Fn.Name.ToString()); return false; }
	if (Fn.bAsync) { OutError = FString::Printf(TEXT("%s() is async (it can wait), so another script can't call it - it would have to finish right away"), *Fn.Name.ToString()); return false; }
	if (Args.Num() < Fn.Required || Args.Num() > Fn.Arity)
	{
		OutError = Fn.Required == Fn.Arity
			? FString::Printf(TEXT("%s() takes %d argument%s, but got %d"), *Fn.Name.ToString(), Fn.Arity, Fn.Arity == 1 ? TEXT("") : TEXT("s"), Args.Num())
			: FString::Printf(TEXT("%s() takes %d to %d arguments, but got %d"), *Fn.Name.ToString(), Fn.Required, Fn.Arity, Args.Num());
		return false;
	}
	if (GChain.Depth >= Limits.MaxScriptCalls)
	{
		OutError = FString::Printf(TEXT("Too many scripts calling each other (%d deep) - are two scripts calling each other forever?"), GChain.Depth);
		return false;
	}

	// A fiber of its own on the C++ stack: the function, its arguments (copied onto this heap) and defaults.
	FFiber Call;
	Call.bCall = true;
	Call.Pc = Fn.Entry;
	CallFibers.Add(&Call); // a root while it runs, and while its arguments are imported
	struct FUnroot
	{
		TArray<FFiber*>& List;
		FFiber* Fiber;
		~FUnroot() { List.RemoveAll([this](const FFiber* F) { return F == Fiber; }); }
	} Unroot{ CallFibers, &Call };
	Call.Stack.SetNum(FMath::Max(Fn.FrameSize, Fn.Arity));
	for (int32 i = 0; i < Args.Num(); ++i)
	{
		if (!Import(Args[i], Call.Stack[i], OutError)) return false;
	}
	for (int32 i = Args.Num(); i < Fn.Arity; ++i) Call.Stack[i] = Fn.Defaults[i - Fn.Required];

	const bool bChained = GChain.bActive; // called from a running program: its budget, its depth
	const int32 Given = bChained ? GChain.Budget : Limits.CallBudget;
	++GChain.Depth;
	const FCallChain Outer = GChain;
	GChain.bActive = false; // this fiber's own host calls set it again, with what's left
	int32 Left = Given;
	if (Left > 0) Left = Run<false>(Call, Left, Host);
	GChain = Outer;
	--GChain.Depth;
	if (bChained) GChain.Budget = Left;

	if (!Call.Error.IsEmpty()) { OutError = Call.Error; return false; }
	if (!Call.bDone)
	{
		OutError = Call.bAwaiting || Call.WakeAt > Now
			? FString::Printf(TEXT("%s() waited, but a function another script calls has to finish right away (make it async and start it with an event instead)"), *Fn.Name.ToString())
			: FString::Printf(TEXT("%s() ran out of instructions (it used the caller's %d) - is it looping forever?"), *Fn.Name.ToString(), Given);
		return false;
	}
	if (GHostRunner && GHostRunner != this) return GHostRunner->Import(Call.Result, OutResult, OutError); // onto the caller's heap
	OutResult = MoveTemp(Call.Result);
	return true;
}

bool FSwagRunner::Import(const FSwagValue& In, FSwagValue& Out, FString& Error, int32 Depth)
{
	if (!In.IsHeap()) { Out = In; return true; } // numbers, text, devices, enums, colors: values, safe anywhere
	if (In.Array->Owner == this) { Out = In; return true; } // already ours
	if (In.Type == FSwagValue::EType::Struct)
	{
		Error = TEXT("Structs can't go from one script to another yet - pass their fields instead");
		return false;
	}
	if (Depth > 16) { Error = TEXT("This value is nested too deeply to hand to another script"); return false; }
	TArray<FSwagValue> Items;
	Items.Reserve(In.Array->Items.Num());
	for (const FSwagValue& Item : In.Array->Items)
	{
		FSwagValue Copy;
		if (!Import(Item, Copy, Error, Depth + 1)) return false;
		Items.Add(MoveTemp(Copy));
	}
	const int32 Cells = 1 + Items.Num();
	if (HeapCells + Cells > Limits.MaxHeapCells) CollectGarbage(&Items);
	if (HeapCells + Cells > Limits.MaxHeapCells) { Error = FString::Printf(TEXT("Out of memory: that script's RAM holds %d values"), Limits.MaxHeapCells); return false; }
	HeapCells += Cells;
	FSwagArray* Array = Heap.Add_GetRef(MakeUnique<FSwagArray>()).Get();
	Array->Owner = this;
	Array->Items = MoveTemp(Items);
	Array->bMap = In.Array->bMap;
	Array->Slots = In.Array->Slots;
	Out = In.Type == FSwagValue::EType::Map ? FSwagValue::MakeMap(Array) : FSwagValue::MakeArray(Array);
	return true;
}

void FSwagRunner::ListenedDevices(FName Event, TArray<FSwagValue>& Out) const
{
	for (const FSwagHandler& H : Program->Handlers)
	{
		if (H.Event == Event && H.Global != INDEX_NONE && Globals[H.Global].Type == FSwagValue::EType::Device) Out.Add(Globals[H.Global]);
	}
}

bool FSwagRunner::IsListening() const
{
	return Program->Handlers.ContainsByPredicate([](const FSwagHandler& H)
	{
		return !(H.Device.IsNone() && H.Event == SwagEvents::Begin); // `on begin` runs once; everything else can come again
	});
}

void FSwagRunner::StartSystemHandlers(FName Event)
{
	auto IsRunning = [](const TArray<FFiber>& List, int32 Handler)
	{
		return List.ContainsByPredicate([Handler](const FFiber& F) { return F.Handler == Handler && !F.bDone; });
	};
	for (int32 i = 0; i < Program->Handlers.Num(); ++i)
	{
		const FSwagHandler& H = Program->Handlers[i];
		if (!H.Device.IsNone() || H.Event != Event) continue;
		// A tick handler that's still busy (it waited, or ran out of budget) isn't stacked up again.
		if (Event == SwagEvents::Tick && (IsRunning(Fibers, i) || IsRunning(Pending, i))) continue;
		StartHandler(i);
	}
}

void FSwagRunner::Tick(double DeltaSeconds, int32 Budget, ISwagHost& Host)
{
	const FDescribeScope Describing(Host);
	Now += DeltaSeconds;
	LastDelta = DeltaSeconds;
	++Frame;

	// LEARN: `on begin` means "once the program is set up", so it waits for the main (top-level) code to finish,
	// however many frames that takes (a long loop, or a wait). `when tick` starts the frame after begin did,
	// so tick code always sees what begin set up.
	if (bBegun)
	{
		StartSystemHandlers(SwagEvents::Tick);
		for (FFiber& F : Fibers) // await tick
		{
			if (F.bAwaiting && F.AwaitDevice.IsNull() && F.AwaitEvent == SwagEvents::Tick) F.bAwaiting = false;
		}
	}

	int32 Remaining = Budget;
	RunFibers(Remaining, Host);

	// The main code finished (this frame or before): start begin now and give it what's left of this frame,
	// so a program whose top level is quick still runs main, then begin, in its first frame.
	if (!bBegun && !bFailed && !Fibers.ContainsByPredicate([](const FFiber& F) { return F.Handler == INDEX_NONE && !F.bDone; }))
	{
		bBegun = true;
		StartSystemHandlers(SwagEvents::Begin);
		RunFibers(Remaining, Host);
	}
	UsedLastTick = Budget - Remaining;

	if (bFailed)
	{
		Fibers.Reset();
		Pending.Reset();
		return;
	}
	Fibers.RemoveAll([](const FFiber& F) { return F.bDone; });
	if (HeapCells > Limits.MaxHeapCells / 2) CollectGarbage();
}

void FSwagRunner::RunFibers(int32& Remaining, ISwagHost& Host)
{
	Fibers.Append(MoveTemp(Pending));
	Pending.Reset();

	auto IsReady = [this](const FFiber& F) { return !F.bDone && !F.bAwaiting && F.WakeAt <= Now; };
	const int32 Num = Fibers.Num();
	int32 Ready = 0;
	for (const FFiber& F : Fibers) Ready += IsReady(F) ? 1 : 0;
	if (Ready == 0 || Remaining <= 0) return;

	// Equal time slices. Fibers run in the order they started (so `when tick` handlers run top to bottom);
	// only when a frame runs out of budget does the starting fiber rotate, so no one is always cut short.
	const int32 Quantum = FMath::Max(1, Remaining / Ready);
	for (int32 i = 0; i < Num && Remaining > 0 && !bFailed; ++i)
	{
		FFiber& F = Fibers[(RoundRobin + i) % Num];
		if (!IsReady(F)) continue;
		const int32 Given = FMath::Min(Quantum, Remaining);
		int32 Slice = Given;
		Execute(F, Slice, Host);
		Remaining -= Given - Slice;
	}
	RoundRobin = (Num && Remaining <= 0) ? (RoundRobin + 1) % Num : 0;
}

void FSwagRunner::GetActiveLines(TArray<FSwagFiberLine>& Out) const
{
	Out.Reset();
	auto Add = [this, &Out](const FFiber& F)
	{
		if (F.bDone || !Program->Code.IsValidIndex(F.Pc)) return;
		FSwagFiberLine& L = Out.AddDefaulted_GetRef();
		L.bWaiting = F.bAwaiting || F.WakeAt > Now;
		L.Line = Program->Code[L.bWaiting && F.Pc > 0 ? F.Pc - 1 : F.Pc].Line; // waiting: the wait itself, not what's after it
		L.bMain = F.Handler == INDEX_NONE;
	};
	for (const FFiber& F : Fibers) Add(F);
	for (const FFiber& F : Pending) Add(F);
}

// ---- maths shared by plain and fused instructions ---------------------------------

bool FSwagRunner::GeneralMath(FFiber& F, const FSwagInstr& I, ESwagOp Op, const FSwagValue& A, const FSwagValue& B, FSwagValue& Out, ISwagHost& Host)
{
	FString Error;
	if (Arithmetic(Op, A, B, Out, Error)) return true;
	Fail(F, I, Error, Host);
	return false;
}

FORCEINLINE bool FSwagRunner::Compare(FFiber& F, const FSwagInstr& I, ESwagOp Op, const FSwagValue& A, const FSwagValue& B, bool& bOutTrue, ISwagHost& Host)
{
	if (A.Type == EType::Int && B.Type == EType::Int)
	{
		switch (Op)
		{
		case ESwagOp::Lt: bOutTrue = A.I < B.I; return true;
		case ESwagOp::Le: bOutTrue = A.I <= B.I; return true;
		case ESwagOp::Gt: bOutTrue = A.I > B.I; return true;
		case ESwagOp::Ge: bOutTrue = A.I >= B.I; return true;
		case ESwagOp::Eq: bOutTrue = A.I == B.I; return true;
		default:          bOutTrue = A.I != B.I; return true;
		}
	}
	if (Op == ESwagOp::Eq || Op == ESwagOp::Ne)
	{
		bOutTrue = A.Equals(B) == (Op == ESwagOp::Eq);
		return true;
	}
	FSwagValue Result;
	if (!GeneralMath(F, I, Op, A, B, Result, Host)) return false;
	bOutTrue = Result.B;
	return true;
}

// ---- stack ----------------------------------------------------------------------

void FSwagStack::Grow()
{
	const int32 NewMax = Max ? Max * 2 : 64;
	FSwagValue* NewData = static_cast<FSwagValue*>(::operator new(sizeof(FSwagValue) * NewMax));
	if (Count) FMemory::Memcpy(NewData, Data, sizeof(FSwagValue) * Count); // relocate: the old copies are never destroyed
	::operator delete(Data);
	Data = NewData;
	Max = NewMax;
}

void FSwagStack::Free()
{
	SetNum(0);
	::operator delete(Data);
	Data = nullptr;
	Max = 0;
}

// ---- heap ----------------------------------------------------------------------

FSwagArray* FSwagRunner::NewArray(TArray<FSwagValue>&& Items, FFiber& F, const FSwagInstr& I, ISwagHost& Host)
{
	const int32 Cells = 1 + Items.Num();
	if (HeapCells + Cells > Limits.MaxHeapCells) CollectGarbage(&Items); // Items are off the stack right now, so root them explicitly
	if (HeapCells + Cells > Limits.MaxHeapCells)
	{
		Fail(F, I, FString::Printf(TEXT("Out of memory: this PC's RAM holds %d values"), Limits.MaxHeapCells), Host);
		return nullptr;
	}
	HeapCells += Cells;
	FSwagArray* Array = Heap.Add_GetRef(MakeUnique<FSwagArray>()).Get();
	Array->Owner = this;
	Array->Items = MoveTemp(Items);
	return Array;
}

/** Mark-and-sweep: everything reachable from globals and fiber stacks survives; the rest is freed. */
void FSwagRunner::CollectGarbage(const TArray<FSwagValue>* ExtraRoots)
{
	TArray<FSwagArray*> Work;
	auto Visit = [&Work](const FSwagValue& V)
	{
		if (V.IsHeap() && !V.Array->bMarked)
		{
			V.Array->bMarked = true;
			Work.Add(V.Array);
		}
	};
	auto VisitFiber = [&Visit](const FFiber& F)
	{
		for (const FSwagValue& V : F.Stack) Visit(V);
	};
	for (const FSwagValue& V : Globals) Visit(V);
	for (const FFiber& F : Fibers) VisitFiber(F);
	for (const FFiber& F : Pending) VisitFiber(F);
	for (const FFiber* F : CallFibers) VisitFiber(*F);
	if (ExtraRoots)
	{
		for (const FSwagValue& V : *ExtraRoots) Visit(V);
	}
	for (const FSwagValue& V : HostPins) Visit(V);
	while (!Work.IsEmpty())
	{
		const FSwagArray* Array = Work.Pop(EAllowShrinking::No);
		for (const FSwagValue& V : Array->Items) Visit(V);
	}

	HeapCells = 0;
	Heap.RemoveAll([this](const TUniquePtr<FSwagArray>& Array)
	{
		if (!Array->bMarked) return true;
		Array->bMarked = false;
		HeapCells += 1 + Array->Items.Num();
		return false;
	});
}


FSwagRunner::FHostResult FSwagRunner::CallHost(ISwagHost& Host, const FSwagValue& Device, FName Method, TConstArrayView<FSwagValue> Args,
	FSwagValue& Out, FString& Error, int32 Budget)
{
	FSwagRunner* const Outer = GHostRunner;
	const FCallChain Chain = GChain;
	GHostRunner = this;
	GChain.Budget = Budget; // a Call into another program from inside this host call spends it
	GChain.bActive = true;
	bHostOutOfMemory = false;
	bool bOk = Device.IsHandle() ? Host.CallHandle(Device.Bits, Method, Args, Out, Error) : Host.CallMethod(Device.GetName(), Method, Args, Out, Error);
	const int32 Left = GChain.Budget;
	GChain.Budget = Chain.Budget;
	GChain.bActive = Chain.bActive;
	GHostRunner = Outer;
	HostPins.Reset(); // the result is about to go in a register, which roots it from here on
	if (bOk && bHostOutOfMemory)
	{
		Error = FString::Printf(TEXT("Out of memory: this PC's RAM holds %d values"), Limits.MaxHeapCells);
		bOk = false;
	}
	return { bOk, Left };
}

FSwagArray* FSwagRunner::HostAlloc(TArray<FSwagValue>&& Items)
{
	const int32 Cells = 1 + Items.Num();
	if (HeapCells + Cells > Limits.MaxHeapCells) CollectGarbage(&Items);
	if (HeapCells + Cells > Limits.MaxHeapCells)
	{
		bHostOutOfMemory = true;
		return nullptr;
	}
	HeapCells += Cells;
	FSwagArray* Array = Heap.Add_GetRef(MakeUnique<FSwagArray>()).Get();
	Array->Owner = this;
	Array->Items = MoveTemp(Items);
	HostPins.Add(FSwagValue::MakeArray(Array)); // a root until the call returns (the GC only follows Items)
	return Array;
}

bool SwagHeap::InHostCall() { return GHostRunner != nullptr; }

FSwagValue SwagHeap::NewArray(TArray<FSwagValue> Items)
{
	FSwagArray* Array = GHostRunner ? GHostRunner->HostAlloc(MoveTemp(Items)) : nullptr;
	if (!Array) return FSwagValue();
	return FSwagValue::MakeArray(Array);
}

FSwagValue SwagHeap::NewMap(TArray<FSwagValue> Pairs)
{
	FSwagArray* Map = GHostRunner ? GHostRunner->HostAlloc(MoveTemp(Pairs)) : nullptr;
	if (!Map) return FSwagValue();
	Map->bMap = true;
	const TArray<FSwagValue> Raw = MoveTemp(Map->Items);
	Map->Items.Reset();
	for (int32 i = 0; i + 1 < Raw.Num(); i += 2)
	{
		if (SwagMap::IsKey(Raw[i]) && !Raw[i + 1].IsNull()) SwagMap::Set(*Map, Raw[i], Raw[i + 1]);
	}
	return FSwagValue::MakeMap(Map);
}

bool FSwagRunner::Reserve(int32 Cells, FFiber& F, const FSwagInstr& I, ISwagHost& Host)
{
	if (HeapCells + Cells > Limits.MaxHeapCells) CollectGarbage();
	if (HeapCells + Cells > Limits.MaxHeapCells)
	{
		Fail(F, I, FString::Printf(TEXT("Out of memory: this PC's RAM holds %d values"), Limits.MaxHeapCells), Host);
		return false;
	}
	HeapCells += Cells;
	return true;
}

bool FSwagRunner::MapKeyOk(const FSwagValue& Key, FFiber& F, const FSwagInstr& I, ISwagHost& Host)
{
	if (SwagMap::IsKey(Key)) return true;
	Fail(F, I, FString::Printf(TEXT("A map key must be text, a whole number, true/false, an enum value or a device - not %s"), *Key.Described()), Host);
	return false;
}

void FSwagRunner::MapColumn(const FSwagArray& Map, int32 Column, TArray<FSwagValue>& Out)
{
	Out.Reserve(SwagMap::Num(Map));
	for (int32 i = Column; i < Map.Items.Num(); i += 2) Out.Add(Map.Items[i]);
}

// ---- errors --------------------------------------------------------------------

const FString& FSwagRunner::RegionAt(int32 Pc) const
{
	const TArray<FSwagRegion>& Regions = Program->Regions;
	int32 Best = 0;
	for (int32 i = 0; i < Regions.Num(); ++i)
	{
		if (Regions[i].Entry <= Pc) Best = i;
	}
	return Regions[Best].Label;
}

FString FSwagRunner::StackTrace(const FFiber& F) const
{
	const int32 Pc = FMath::Max(F.Pc - 1, 0);
	FString Out = FString::Printf(TEXT("\n    in %s, line %d"), *RegionAt(Pc), Program->Code[Pc].Line);
	for (int32 i = F.Frames.Num() - 1; i >= 0; --i)
	{
		const int32 CallPc = F.Frames[i].ReturnPc - 1;
		Out += FString::Printf(TEXT("\n    called from %s, line %d"), *RegionAt(CallPc), Program->Code[CallPc].Line);
	}
	return Out;
}

void FSwagRunner::Fail(FFiber& F, const FSwagInstr& I, const FString& Message, ISwagHost& Host)
{
	F.Pc = static_cast<int32>(&I - Program->Code.GetData()) + 1; // just past I, as if it had run: what StackTrace expects
	if (F.bCall) // the caller gets the error (with this program's part of the stack); this program keeps running
	{
		if (F.Error.IsEmpty()) F.Error = Message + StackTrace(F);
		F.bDone = true;
		return;
	}
	if (bFailed) return;
	bFailed = true;
	F.bDone = true;
	Host.RuntimeError({ { I.Line, 0, 0 }, Message + StackTrace(F) });
}

// ---- execution -----------------------------------------------------------------

void FSwagRunner::Execute(FFiber& F, int32& Budget, ISwagHost& Host)
{
	// LEARN: two copies of the loop, stamped out by the template: the normal one doesn't even look at stepping.
	// And the budget is passed by value and returned, so it lives in a register instead of being written back to
	// memory on every instruction.
	Budget = bStepLines ? Run<true>(F, Budget, Host) : Run<false>(F, Budget, Host);
}

template <bool bStep>
int32 FSwagRunner::Run(FFiber& F, int32 Budget, ISwagHost& Host)
{
	const FSwagProgram& P = *Program;
	const FSwagValue* const K = P.Constants.GetData();
	FSwagStack& S = F.Stack;

	// LEARN: R points at this call's register 0. It's only re-read when a call or return moves the window
	// (or might grow the stack and move it in memory), so register access is one add, not a lookup.
	FSwagValue* R = S.GetData() + F.Base;
	auto RK = [&R, K](int32 X) -> const FSwagValue& { return X >= 0 ? R[X] : K[-1 - X]; };

	// The instruction pointer lives in a local (a register, for the C++ compiler) and goes back into F.Pc only
	// when this slice ends. Fail works out the position from the instruction it's given.
	const FSwagInstr* const Code = P.Code.GetData();
	const FSwagInstr* Ip = Code + F.Pc;

	[[maybe_unused]] const int32 StartLine = Ip->Line;
	[[maybe_unused]] const int32 Given = Budget;
	while (Budget > 0 && !F.bDone) // Fail ends the fiber too, so bDone covers errors
	{
		if constexpr (bStep)
		{
			if (Budget < Given && Ip->Line != StartLine) break; // one line per tick: stop where the next begins
		}
		--Budget;
		const FSwagInstr& I = *Ip++;
		switch (I.Op)
		{
		case ESwagOp::LoadK:     R[I.A] = K[I.B]; break;
		case ESwagOp::Move:      if (I.A != I.B) R[I.A] = R[I.B]; break;
		case ESwagOp::GetGlobal: R[I.A] = Globals[I.B]; break;
		case ESwagOp::SetGlobal: Globals[I.A] = RK(I.B); break;
		case ESwagOp::Me:        R[I.A] = Me; break;
		case ESwagOp::Jump:      Ip = Code + I.A; break;
		case ESwagOp::Halt:      F.bDone = true; break;

		// LEARN: fast paths. Most maths is int with int (or float with float): checked first and done in place.
		// Everything else (mixing, strings, errors) goes through Arithmetic.
		case ESwagOp::Add:
		case ESwagOp::Sub:
		case ESwagOp::Mul:
		{
			const FSwagValue& A = RK(I.B);
			const FSwagValue& B = RK(I.C);
			if (A.Type == EType::Int && B.Type == EType::Int) { R[I.A].SetInt(IntMath(I.Op, A.I, B.I)); break; }
			if (A.Type == EType::Float && B.Type == EType::Float)
			{
				R[I.A].SetFloat(I.Op == ESwagOp::Add ? A.F + B.F : I.Op == ESwagOp::Sub ? A.F - B.F : A.F * B.F);
				break;
			}
			FSwagValue Result;
			if (GeneralMath(F, I, I.Op, A, B, Result, Host)) R[I.A] = MoveTemp(Result);
			break;
		}
		case ESwagOp::Div:
		case ESwagOp::Mod:
		{
			FSwagValue Result;
			if (GeneralMath(F, I, I.Op, RK(I.B), RK(I.C), Result, Host)) R[I.A] = MoveTemp(Result);
			break;
		}
		case ESwagOp::Eq: case ESwagOp::Ne: case ESwagOp::Lt: case ESwagOp::Le: case ESwagOp::Gt: case ESwagOp::Ge:
		{
			bool bTrue;
			if (Compare(F, I, I.Op, RK(I.B), RK(I.C), bTrue, Host)) R[I.A].SetBool(bTrue);
			break;
		}
		case ESwagOp::Neg:
		{
			const FSwagValue& V = RK(I.B);
			if (V.Type == EType::Int) R[I.A].SetInt(static_cast<int64>(0 - static_cast<uint64>(V.I)));
			else if (V.Type == EType::Float) R[I.A].SetFloat(-V.F);
			else Fail(F, I, FString::Printf(TEXT("Can't make %s negative"), *V.Described()), Host);
			break;
		}
		case ESwagOp::Not:
		{
			const FSwagValue& V = RK(I.B);
			if (V.Type != EType::Bool) { Fail(F, I, NotABool(V), Host); break; }
			R[I.A].SetBool(!V.B);
			break;
		}
		case ESwagOp::Concat:
		{
			FString Text;
			for (int32 i = 0; i < I.C; ++i) Text += R[I.B + i].ToString();
			R[I.A] = FSwagValue::MakeString(MoveTemp(Text));
			break;
		}

		case ESwagOp::JumpIf:
		{
			const FSwagValue& Cond = R[I.B];
			if (Cond.Type != EType::Bool) { Fail(F, I, NotABool(Cond), Host); break; }
			if (Cond.B == (I.C != 0)) Ip = Code + I.A;
			break;
		}
		case ESwagOp::JumpIfNull:    if (Missing(R[I.B], Host)) Ip = Code + I.A; break;   // an entity that's gone counts as missing
		case ESwagOp::JumpIfNotNull: if (!Missing(R[I.B], Host)) Ip = Code + I.A; break;

		// Compare and jump in one: `while n < 10` is one of these per round.
		case ESwagOp::LtJump: case ESwagOp::LeJump: case ESwagOp::GtJump: case ESwagOp::GeJump:
		case ESwagOp::EqJump: case ESwagOp::NeJump:
		{
			const FSwagValue& A = RK(I.B);
			const FSwagValue& B = RK(I.C);
			static constexpr ESwagOp Plain[] = { ESwagOp::Eq, ESwagOp::Ne, ESwagOp::Lt, ESwagOp::Le, ESwagOp::Gt, ESwagOp::Ge };
			bool bTrue;
			if (!Compare(F, I, Plain[static_cast<int32>(I.Op) - static_cast<int32>(ESwagOp::EqJump)], A, B, bTrue, Host)) break;
			if (!bTrue) Ip = Code + I.A;
			break;
		}

		// The compiler proved the types: no checks.
		case ESwagOp::AddII: R[I.A].SetInt(static_cast<int64>(static_cast<uint64>(RK(I.B).I) + static_cast<uint64>(RK(I.C).I))); break;
		case ESwagOp::SubII: R[I.A].SetInt(static_cast<int64>(static_cast<uint64>(RK(I.B).I) - static_cast<uint64>(RK(I.C).I))); break;
		case ESwagOp::MulII: R[I.A].SetInt(static_cast<int64>(static_cast<uint64>(RK(I.B).I) * static_cast<uint64>(RK(I.C).I))); break;
		case ESwagOp::AddFF: R[I.A].SetFloat(RK(I.B).F + RK(I.C).F); break;
		case ESwagOp::SubFF: R[I.A].SetFloat(RK(I.B).F - RK(I.C).F); break;
		case ESwagOp::MulFF: R[I.A].SetFloat(RK(I.B).F * RK(I.C).F); break;
		case ESwagOp::EqJumpII: if (!(RK(I.B).I == RK(I.C).I)) Ip = Code + I.A; break;
		case ESwagOp::NeJumpII: if (!(RK(I.B).I != RK(I.C).I)) Ip = Code + I.A; break;
		case ESwagOp::LtJumpII: if (!(RK(I.B).I < RK(I.C).I)) Ip = Code + I.A; break;
		case ESwagOp::LeJumpII: if (!(RK(I.B).I <= RK(I.C).I)) Ip = Code + I.A; break;
		case ESwagOp::GtJumpII: if (!(RK(I.B).I > RK(I.C).I)) Ip = Code + I.A; break;
		case ESwagOp::GeJumpII: if (!(RK(I.B).I >= RK(I.C).I)) Ip = Code + I.A; break;
		case ESwagOp::IntToFloat:
			if (R[I.A].Type == EType::Int) R[I.A].SetFloat(static_cast<double>(R[I.A].I));
			break;
		case ESwagOp::CheckType:
		{
			FSwagValue& V = R[I.A];
			const EType Wanted = static_cast<EType>(I.B);
			if (V.Type == Wanted) break;
			if (Wanted == EType::Float && V.Type == EType::Int) { V.SetFloat(static_cast<double>(V.I)); break; }
			static const TCHAR* const Wanting[] = { TEXT("null"), TEXT("true or false"), TEXT("an int"), TEXT("a float"), TEXT("a string"),
				TEXT("a device"), TEXT("an array"), TEXT("an enum value"), TEXT("a struct"), TEXT("a color"), TEXT("a map") };
			Fail(F, I, FString::Printf(TEXT("'%s' must be %s, but this is %s"), *P.Names[I.C].ToString(), Wanting[static_cast<int32>(Wanted)], *V.Described()), Host);
			break;
		}

		case ESwagOp::Unwrap:
			if (R[I.A].IsNull()) Fail(F, I, TEXT("This value is null, so ! can't unwrap it - check it with if, or use ?. or ??"), Host);
			break;
		case ESwagOp::ExpectArray:
			if (R[I.A].Type != EType::Array)
			{
				Fail(F, I, FString::Printf(TEXT("`are` needs a list of values or an array, but got %s"), *R[I.A].Described()), Host);
			}
			break;

		case ESwagOp::MakeArray:
		{
			TArray<FSwagValue> Items;
			Items.Append(R + I.B, I.C);
			FSwagArray* Array = NewArray(MoveTemp(Items), F, I, Host);
			if (Array) R[I.A] = FSwagValue::MakeArray(Array);
			break;
		}
		case ESwagOp::MakeMap:
		{
			TArray<FSwagValue> Pairs;
			Pairs.Append(R + I.B, I.C * 2);
			FSwagArray* Map = NewArray(MoveTemp(Pairs), F, I, Host); // roots the pairs while it may collect
			if (!Map) break;
			Map->bMap = true;
			const TArray<FSwagValue> Raw = MoveTemp(Map->Items);
			Map->Items.Reset();
			bool bOk = true;
			for (int32 Pair = 0; Pair < I.C && bOk; ++Pair)
			{
				bOk = MapKeyOk(Raw[Pair * 2], F, I, Host);
				if (bOk && !Raw[Pair * 2 + 1].IsNull()) SwagMap::Set(*Map, Raw[Pair * 2], Raw[Pair * 2 + 1]); // ["a": null] has no "a"; a repeated key: the last wins
			}
			if (bOk) R[I.A] = FSwagValue::MakeMap(Map);
			break;
		}
		case ESwagOp::ForItem:
		case ESwagOp::ForPair:
		{
			// LEARN: foreach walks a map's pairs in place, like an array (no copy of the keys): the loop asks
			// Len again every round, so removing pairs inside the loop is safe - it just skips the pair moved down.
			const FSwagValue& Items = R[I.B];
			const int32 At = static_cast<int32>(R[I.C].I);
			const bool bMap = Items.Type == EType::Map;
			if (!bMap && Items.Type != EType::Array) { Fail(F, I, FString::Printf(TEXT("foreach needs an array or a map, but got %s"), *Items.Described()), Host); break; }
			const FSwagArray& From = *Items.Array; // before writing R[A], which may be R[B]
			if (I.Op == ESwagOp::ForItem) { R[I.A] = From.Items[bMap ? At * 2 : At]; break; }
			const FSwagValue Second = From.Items[bMap ? At * 2 + 1 : At];
			R[I.A] = bMap ? From.Items[At * 2] : FSwagValue::MakeInt(At);
			R[I.A + 1] = Second;
			break;
		}
		case ESwagOp::MakeStruct:
		{
			const FSwagStructType& Type = P.Structs[I.B];
			TArray<FSwagValue> Items;
			Items.Append(R + I.C, Type.Fields.Num());
			FSwagArray* Object = NewArray(MoveTemp(Items), F, I, Host);
			if (!Object) break;
			Object->Struct = &Type;
			R[I.A] = FSwagValue::MakeStruct(Object);
			break;
		}

		case ESwagOp::JumpIfField:
		{
			FSwagValue& Target = R[I.B];
			const int32 Field = Target.Type == EType::Struct && Target.Array ? Target.Array->Struct->FieldIndex(P.Names[I.C]) : INDEX_NONE;
			if (Field != INDEX_NONE)
			{
				Target = FSwagValue(Target.Array->Items[Field]); // copy first: Target owns the array pointer we read from
				Ip = Code + I.A;
			}
			break;
		}

		case ESwagOp::SetMember:
		{
			const FSwagValue& Target = R[I.A];
			const FSwagValue& Value = RK(I.C);
			const FName Member = P.Names[I.B];
			if (Target.Type == EType::Struct && Target.Array)
			{
				const int32 Field = Target.Array->Struct->FieldIndex(Member);
				if (Field == INDEX_NONE) { Fail(F, I, NoFieldMessage(*Target.Array->Struct, Member), Host); break; }
				Target.Array->Items[Field] = FSwagValue(Value);
				break;
			}
			if (Target.Type == EType::Device)
			{
				FSwagValue Ignored;
				FString Error;
				const FName Setter(*(TEXT("Set") + Member.ToString()));
				const FSwagValue Arg = Value; // copies: the host may cause a call that moves the stack
				const FSwagValue Device = Target;
				const FHostResult Done = CallHost(Host, Device, Setter, TConstArrayView<FSwagValue>(&Arg, 1), Ignored, Error, Budget);
				Budget = Done.Budget;
				R = S.GetData() + F.Base;
				if (!Done.bOk) Fail(F, I, Error, Host);
				break;
			}
			Fail(F, I, Target.IsNull()
				? FString::Printf(TEXT("Can't set '%s' on null - check it first"), *Member.ToString())
				: FString::Printf(TEXT("Can't set '%s' on %s - only structs and devices have fields"), *Member.ToString(), *Target.Described()), Host);
			break;
		}

		case ESwagOp::Index:
		{
			const FSwagValue& Target = R[I.B];
			const FSwagValue& Index = RK(I.C);
			if (Target.Type == EType::Map)
			{
				if (!MapKeyOk(Index, F, I, Host)) break;
				const FSwagValue* Found = SwagMap::Find(*Target.Array, Index);
				R[I.A] = Found ? *Found : FSwagValue(); // missing: null, so `stock["gold"] ?? 0` works
				break;
			}
			if (Target.Type != EType::Array) { Fail(F, I, FString::Printf(TEXT("Only arrays and maps can use [ ], but this is %s"), *Target.Described()), Host); break; }
			if (Index.Type != EType::Int) { Fail(F, I, FString::Printf(TEXT("An array index must be an int, but this is %s"), *Index.Described()), Host); break; }
			const FSwagArray* Array = Target.Array; // before writing R[A], which may be Target's register
			if (Index.I < 0 || Index.I >= Array->Items.Num())
			{
				Fail(F, I, FString::Printf(TEXT("Index %lld is outside the array, which has %d items (0 to %d)"),
					static_cast<long long>(Index.I), Array->Items.Num(), Array->Items.Num() - 1), Host);
				break;
			}
			R[I.A] = Array->Items[static_cast<int32>(Index.I)];
			break;
		}
		case ESwagOp::SetIndex:
		{
			const FSwagValue& Target = R[I.A];
			const FSwagValue& Index = RK(I.B);
			if (Target.Type == EType::Map)
			{
				if (!MapKeyOk(Index, F, I, Host)) break;
				const FSwagValue& Value = RK(I.C);
				if (Value.IsNull()) { SwagMap::Remove(*Target.Array, Index); break; } // m[k] = null removes k
				if (!SwagMap::Find(*Target.Array, Index) && !Reserve(2, F, I, Host)) break;
				SwagMap::Set(*Target.Array, Index, Value);
				break;
			}
			if (Target.Type != EType::Array) { Fail(F, I, FString::Printf(TEXT("Only arrays and maps can use [ ], but this is %s"), *Target.Described()), Host); break; }
			if (Index.Type != EType::Int || Index.I < 0 || Index.I >= Target.Array->Items.Num())
			{
				Fail(F, I, FString::Printf(TEXT("Index %s is outside the array, which has %d items"), *Index.ToString(), Target.Array->Items.Num()), Host);
				break;
			}
			Target.Array->Items[static_cast<int32>(Index.I)] = RK(I.C);
			break;
		}
		case ESwagOp::Len:
		{
			const FSwagValue& Items = R[I.B];
			if (Items.Type == EType::Map) { R[I.A].SetInt(SwagMap::Num(*Items.Array)); break; }
			if (Items.Type != EType::Array) { Fail(F, I, FString::Printf(TEXT("foreach needs an array or a map, but got %s"), *Items.Described()), Host); break; }
			R[I.A].SetInt(Items.Array->Items.Num());
			break;
		}

		// x++ / x += 3 / x -= 1 with a whole-number literal: one instruction instead of four.
		case ESwagOp::AddInt:
		case ESwagOp::AddGlobalInt:
		{
			FSwagValue& V = I.Op == ESwagOp::AddInt ? R[I.A] : Globals[I.A];
			if (V.Type == EType::Int) V.I = static_cast<int64>(static_cast<uint64>(V.I) + static_cast<uint64>(static_cast<int64>(I.B)));
			else if (V.Type == EType::Float) V.F += I.B;
			else
			{
				const bool bAdd = I.B >= 0; // so a mistake says '-' for x -= 1
				FSwagValue Result;
				if (GeneralMath(F, I, bAdd ? ESwagOp::Add : ESwagOp::Sub, V, FSwagValue::MakeInt(bAdd ? I.B : -static_cast<int64>(I.B)), Result, Host))
				{
					V = MoveTemp(Result);
				}
			}
			break;
		}

		case ESwagOp::Call:
		{
			if (F.Frames.Num() >= Limits.MaxCallDepth)
			{
				Fail(F, I, TEXT("Too many calls inside calls - is a function calling itself forever?"), Host);
				break;
			}
			const FSwagFunction& Fn = P.Functions[I.A];
			F.Frames.Add({ static_cast<int32>(Ip - Code), F.Base, S.Num() });
			F.Base += I.B;                     // the arguments are the callee's first registers
			S.SetNum(F.Base + Fn.FrameSize);   // its locals and temporaries above them (this may move the stack)
			Ip = Code + Fn.Entry;
			R = S.GetData() + F.Base;
			break;
		}
		case ESwagOp::Return:
		{
			if (F.Frames.IsEmpty()) // a spell or handler finishing - or a Call, which hands back the result
			{
				if (F.bCall) F.Result = RK(I.A);
				F.bDone = true;
				break;
			}
			FSwagValue Result = RK(I.A);
			const FFrame Caller = F.Frames.Pop(EAllowShrinking::No);
			S[F.Base] = MoveTemp(Result);  // the callee's register 0 is the caller's register the call was made from
			S.SetNum(Caller.StackTop);     // drop the callee's registers
			Ip = Code + Caller.ReturnPc;
			F.Base = Caller.Base;
			R = S.GetData() + F.Base;
			break;
		}

		case ESwagOp::CallMethod:
		{
			FSwagValue& Target = R[I.A];
			const FName Method = P.Names[I.B];
			if (Target.Type == EType::Struct && Target.Array)
			{
				const FSwagStructType& Type = *Target.Array->Struct;
				const int32 Field = Type.FieldIndex(Method);
				if (Field == INDEX_NONE || I.C > 0)
				{
					Fail(F, I, Field == INDEX_NONE ? NoFieldMessage(Type, Method)
						: FString::Printf(TEXT("'%s' is a field of %s, not a function - read it like: x.%s"),
							*Method.ToString(), *Type.Name.ToString(), *Method.ToString()), Host);
					break;
				}
				Target = FSwagValue(Target.Array->Items[Field]); // copy first: Target owns the array pointer
				break;
			}
			if (Target.Type != EType::Device)
			{
				Fail(F, I, Target.IsNull()
					? FString::Printf(TEXT("Can't call '%s' on null - check it first, or use ?."), *Method.ToString())
					: FString::Printf(TEXT("'%s' only works on devices, but this is %s"), *Method.ToString(), *Target.Described()), Host);
				break;
			}
			FSwagValue Result;
			FString Error;
			const FSwagValue Device = Target; // a copy: a call into this same program (me.open) may grow the stack
			const FHostResult Done = CallHost(Host, Device, Method, TConstArrayView<FSwagValue>(R + I.A + 1, I.C), Result, Error, Budget);
			Budget = Done.Budget;
			R = S.GetData() + F.Base;
			if (!Done.bOk)
			{
				Fail(F, I, Error, Host);
				break;
			}
			R[I.A] = MoveTemp(Result);
			break;
		}

		case ESwagOp::CallBuiltin:
			if (!Builtin(F, I, Host)) { F.Pc = static_cast<int32>(Ip - Code); return Budget; } // yielded (wait)
			break;

		case ESwagOp::AwaitEvent:
		{
			FSwagValue AwaitDevice; // B < 0: the computer's own event (await tick)
			if (I.B >= 0)
			{
				const FSwagValue& Device = R[I.B];
				if (Device.Type != EType::Device) { Fail(F, I, FString::Printf(TEXT("await needs a device event, but this is %s"), *Device.Described()), Host); break; }
				AwaitDevice = Device;
			}
			F.bAwaiting = true;
			F.AwaitDevice = MoveTemp(AwaitDevice);
			F.AwaitEvent = P.Names[I.A];
			F.Pc = static_cast<int32>(Ip - Code);
			return Budget; // yield until Emit wakes us
		}

		case ESwagOp::EmitEvent:
		{
			if (Me.Type != EType::Device) { Fail(F, I, TEXT("Only a script running on something can emit events (this one has no me)"), Host); break; }
			TArray<FSwagValue> Values; // copies: listeners may grow this stack
			for (int32 a = 0; a < I.C; ++a) Values.Add(R[I.B + a]);
			FString Error;
			FSwagRunner* const Outer = GHostRunner;
			GHostRunner = this;
			const bool bOk = Host.EmitEvent(Me, P.Names[I.A], TConstArrayView<FSwagValue>(Values.GetData(), Values.Num()), Error);
			GHostRunner = Outer;
			R = S.GetData() + F.Base;
			if (!bOk) Fail(F, I, Error, Host);
			break;
		}
		}
	}
	F.Pc = static_cast<int32>(Ip - Code);
	return Budget;
}

// ---- math builtins ---------------------------------------------------------------

namespace
{
	/** A whole-number double -> int64, or false if it doesn't fit. */
	bool FitsInt(double D, int64& Out)
	{
		if (!(D >= -9223372036854775808.0 && D < 9223372036854775808.0)) return false; // also rejects NaN
		Out = static_cast<int64>(D);
		return true;
	}

	/** 0..255, rounded, clamped: colors computed from math may stray a little past the ends. */
	uint8 ToByte(double D)
	{
		D = D < 0.0 ? 0.0 : D > 255.0 ? 255.0 : D;
		return static_cast<uint8>(FMath::FloorToDouble(D + 0.5));
	}

	double Unit(double D) { return D < 0.0 ? 0.0 : D > 1.0 ? 1.0 : D; }

	/** Integer power with wrap-around, like the rest of int math. Exponent >= 0. */
	int64 IntPow(int64 Base, int64 Exp)
	{
		uint64 Result = 1, B = static_cast<uint64>(Base);
		for (uint64 E = static_cast<uint64>(Exp); E; E >>= 1)
		{
			if (E & 1) Result *= B;
			B *= B;
		}
		return static_cast<int64>(Result);
	}
}

bool FSwagRunner::MathBuiltin(ESwagBuiltin Which, const TCHAR* Name, TConstArrayView<FSwagValue> Args, FSwagValue& Result, FString& OutError) const
{
	auto NeedNumbers = [&](TConstArrayView<FSwagValue> Values) -> bool
	{
		for (const FSwagValue& V : Values)
		{
			if (!V.IsNumber())
			{
				OutError = FString::Printf(TEXT("%s needs numbers, but got %s"), Name, *V.Described());
				return false;
			}
		}
		return true;
	};
	auto AllInts = [](TConstArrayView<FSwagValue> Values)
	{
		for (const FSwagValue& V : Values) if (V.Type != EType::Int) return false;
		return true;
	};
	auto Less = [](const FSwagValue& A, const FSwagValue& B) // exact for two ints, even huge ones
	{
		return A.Type == EType::Int && B.Type == EType::Int ? A.I < B.I : A.AsDouble() < B.AsDouble();
	};
	auto ToWhole = [&](double D) -> bool
	{
		int64 N;
		if (!FitsInt(D, N))
		{
			OutError = FString::Printf(TEXT("%s: the answer is too big to be an int"), Name);
			return false;
		}
		Result = FSwagValue::MakeInt(N);
		return true;
	};

	switch (Which)
	{
	case ESwagBuiltin::Abs:
		if (!NeedNumbers(Args)) return false;
		Result = Args[0].Type == EType::Int
			? FSwagValue::MakeInt(Args[0].I < 0 ? static_cast<int64>(0 - static_cast<uint64>(Args[0].I)) : Args[0].I) // wraps like other int math
			: FSwagValue::MakeFloat(FMath::Abs(Args[0].F));
		return true;

	case ESwagBuiltin::Min:
	case ESwagBuiltin::Max:
	{
		TConstArrayView<FSwagValue> Items = Args;
		if (Args.Num() == 1)
		{
			if (Args[0].Type != EType::Array || !Args[0].Array)
			{
				OutError = FString::Printf(TEXT("%s needs two or more numbers, or a list: %s(a, b) or %s(list)"), Name, Name, Name);
				return false;
			}
			Items = TConstArrayView<FSwagValue>(Args[0].Array->Items.GetData(), Args[0].Array->Items.Num());
			if (Items.Num() == 0)
			{
				OutError = FString::Printf(TEXT("%s of an empty list has no answer"), Name);
				return false;
			}
		}
		if (!NeedNumbers(Items)) return false;
		const FSwagValue* Best = &Items[0];
		for (const FSwagValue& V : Items)
		{
			if (Which == ESwagBuiltin::Min ? Less(V, *Best) : Less(*Best, V)) Best = &V;
		}
		Result = AllInts(Items) ? *Best : FSwagValue::MakeFloat(Best->AsDouble());
		return true;
	}

	case ESwagBuiltin::Clamp:
	{
		if (!NeedNumbers(Args)) return false;
		const FSwagValue &X = Args[0], &Lo = Args[1], &Hi = Args[2];
		if (Less(Hi, Lo))
		{
			OutError = FString::Printf(TEXT("clamp's low limit (%s) is above its high limit (%s)"), *Lo.ToString(), *Hi.ToString());
			return false;
		}
		const FSwagValue& Picked = Less(X, Lo) ? Lo : Less(Hi, X) ? Hi : X;
		Result = AllInts(Args) ? Picked : FSwagValue::MakeFloat(Picked.AsDouble());
		return true;
	}

	case ESwagBuiltin::Round:
	case ESwagBuiltin::Floor:
	case ESwagBuiltin::Ceil:
	{
		if (!NeedNumbers(Args)) return false;
		if (Args[0].Type == EType::Int) { Result = Args[0]; return true; }
		const double D = Args[0].F;
		const double Whole =
			Which == ESwagBuiltin::Floor ? FMath::FloorToDouble(D) :
			Which == ESwagBuiltin::Ceil  ? FMath::CeilToDouble(D) :
			(D < 0.0 ? -FMath::FloorToDouble(-D + 0.5) : FMath::FloorToDouble(D + 0.5)); // 2.5 -> 3, -2.5 -> -3
		return ToWhole(Whole);
	}

	case ESwagBuiltin::Sqrt:
		if (!NeedNumbers(Args)) return false;
		if (Args[0].AsDouble() < 0.0)
		{
			OutError = FString::Printf(TEXT("sqrt can't take a negative number (got %s)"), *Args[0].ToString());
			return false;
		}
		Result = FSwagValue::MakeFloat(FMath::Sqrt(Args[0].AsDouble()));
		return true;

	case ESwagBuiltin::Pow:
	{
		if (!NeedNumbers(Args)) return false;
		if (AllInts(Args) && Args[1].I >= 0)
		{
			Result = FSwagValue::MakeInt(IntPow(Args[0].I, Args[1].I));
			return true;
		}
		const double R = FMath::Pow(Args[0].AsDouble(), Args[1].AsDouble());
		if (FMath::IsNaN(R))
		{
			OutError = FString::Printf(TEXT("pow(%s, %s) has no real answer (a negative number to a fractional power)"), *Args[0].ToString(), *Args[1].ToString());
			return false;
		}
		Result = FSwagValue::MakeFloat(R);
		return true;
	}

	case ESwagBuiltin::Lerp:
	{
		if (Args[0].Type == EType::Color || Args[1].Type == EType::Color) // lerp(red, blue, 0.5): a fade
		{
			if (Args[0].Type != EType::Color || Args[1].Type != EType::Color || !Args[2].IsNumber())
			{
				OutError = TEXT("lerp needs two numbers or two colors, then how far: lerp(red, blue, 0.5)");
				return false;
			}
			const double T = Args[2].AsDouble();
			uint8 Mixed[4];
			for (int32 i = 0; i < 4; ++i)
			{
				const double From = Args[0].ColorChannel(i), To = Args[1].ColorChannel(i);
				Mixed[i] = ToByte(From + (To - From) * T);
			}
			Result = FSwagValue::MakeColor(Mixed[0], Mixed[1], Mixed[2], Mixed[3]);
			return true;
		}
		if (!NeedNumbers(Args)) return false;
		const double A = Args[0].AsDouble(), B = Args[1].AsDouble(), T = Args[2].AsDouble();
		Result = FSwagValue::MakeFloat(A + (B - A) * T);
		return true;
	}

	case ESwagBuiltin::Rgb:
		if (!NeedNumbers(Args)) return false;
		Result = FSwagValue::MakeColor(ToByte(Args[0].AsDouble()), ToByte(Args[1].AsDouble()), ToByte(Args[2].AsDouble()),
			Args.Num() > 3 ? ToByte(Args[3].AsDouble()) : 255);
		return true;

	case ESwagBuiltin::Hsv:
	{
		if (!NeedNumbers(Args)) return false;
		double Hue = FMath::Fmod(Args[0].AsDouble(), 360.0);
		if (Hue < 0.0) Hue += 360.0; // -30 is 330: hue goes round
		const double Value = Unit(Args[2].AsDouble());
		const double Chroma = Value * Unit(Args[1].AsDouble());
		const double Second = Chroma * (1.0 - FMath::Abs(FMath::Fmod(Hue / 60.0, 2.0) - 1.0));
		double Rgb[3] = { 0.0, 0.0, 0.0 };
		switch (static_cast<int32>(Hue / 60.0)) // which sixth of the color wheel
		{
		case 0:  Rgb[0] = Chroma; Rgb[1] = Second; break;
		case 1:  Rgb[0] = Second; Rgb[1] = Chroma; break;
		case 2:  Rgb[1] = Chroma; Rgb[2] = Second; break;
		case 3:  Rgb[1] = Second; Rgb[2] = Chroma; break;
		case 4:  Rgb[0] = Second; Rgb[2] = Chroma; break;
		default: Rgb[0] = Chroma; Rgb[2] = Second; break;
		}
		const double Lift = Value - Chroma;
		Result = FSwagValue::MakeColor(ToByte((Rgb[0] + Lift) * 255.0), ToByte((Rgb[1] + Lift) * 255.0), ToByte((Rgb[2] + Lift) * 255.0));
		return true;
	}

	default:
		OutError = TEXT("not a math builtin");
		return false;
	}
}

FString FSwagRunner::NoFieldMessage(const FSwagStructType& Type, FName Field)
{
	TArray<FString> Fields;
	for (const FName& Name : Type.Fields) Fields.Add(Name.ToString());
	return FString::Printf(TEXT("%s has no field '%s'%s (its fields: %s)"),
		*Type.Name.ToString(), *Field.ToString(), *Swag::Suggest(Field.ToString(), Fields), *FString::Join(Fields, TEXT(", ")));
}

/** Runs builtin I.B on the I.C args in registers from I.A. Returns false when the fiber yields. */
bool FSwagRunner::Builtin(FFiber& F, const FSwagInstr& I, ISwagHost& Host)
{
	// Arguments in R[A] .. R[A+C-1]; the result goes in R[A].
	FSwagValue* const Base = F.Stack.GetData() + F.Base + I.A;
	const TConstArrayView<FSwagValue> Args(Base, I.C);
	const TCHAR* const Name = Swag::GetBuiltin(I.B).Name; // a plain pointer: an FString here cost an allocation per call
	FSwagValue Result;
	auto Finish = [&] { *Base = MoveTemp(Result); };
	auto Expect = [&](int32 Arg, EType Type, const TCHAR* What) -> bool
	{
		if (Args[Arg].Type == Type) return true;
		Fail(F, I, FString::Printf(TEXT("%s needs %s, but got %s"), Name, What, *Args[Arg].Described()), Host);
		return false;
	};

	switch (static_cast<ESwagBuiltin>(I.B))
	{
	case ESwagBuiltin::Print:
	{
		FString Line;
		for (int32 i = 0; i < Args.Num(); ++i)
		{
			if (i > 0) Line += TEXT(" ");
			Line += Args[i].ToString();
		}
		Host.Print(Line);
		break;
	}
	case ESwagBuiltin::Random:
		if (Args.Num() == 0) Result = FSwagValue::MakeFloat(FMath::FRand());
		else if (Args.Num() == 2 && Args[0].Type == EType::Int && Args[1].Type == EType::Int)
		{
			const int64 Lo = FMath::Min(Args[0].I, Args[1].I), Hi = FMath::Max(Args[0].I, Args[1].I);
			const int64 Span = Hi - Lo + 1;
			Result = FSwagValue::MakeInt(Lo + FMath::Min(static_cast<int64>(FMath::FRand() * static_cast<double>(Span)), Span - 1));
		}
		else if (Args.Num() == 2 && Args[0].IsNumber() && Args[1].IsNumber())
			Result = FSwagValue::MakeFloat(FMath::FRandRange(Args[0].AsDouble(), Args[1].AsDouble()));
		else { Fail(F, I, TEXT("random takes no arguments, or two numbers: random(1, 6)"), Host); return true; }
		break;
	case ESwagBuiltin::Wait:
		if (!Args[0].IsNumber()) { Fail(F, I, FString::Printf(TEXT("wait needs a time, like: wait 2s - but got %s"), *Args[0].Described()), Host); return true; }
		F.WakeAt = Now + FMath::Max(0.0, Args[0].AsDouble());
		Finish();
		return false; // yield
	case ESwagBuiltin::Assert:
		if (!Expect(0, EType::Bool, TEXT("true or false"))) return true;
		if (!Args[0].B)
		{
			Fail(F, I, Args.Num() > 1 ? TEXT("assert failed: ") + Args[1].ToString() : FString(TEXT("assert failed")), Host);
			return true;
		}
		break;
	case ESwagBuiltin::Find:
		if (!Expect(0, EType::String, TEXT("a device name in quotes"))) return true;
		{
			const FString Wanted = Args[0].GetString(); // a copy: the host may grow the stack Args points into
			Result = Host.FindDevice(Wanted);
		}
		break;
	case ESwagBuiltin::IsValid:
		Result = FSwagValue::MakeBool(Args[0].IsHandle() ? Host.IsHandleAlive(Args[0].Bits)
			: Args[0].Type == EType::Device ? Host.IsDeviceAlive(Args[0].GetName()) : !Args[0].IsNull());
		break;
	case ESwagBuiltin::Add:
		if (Args[0].Type == EType::Map) { Fail(F, I, TEXT("Maps don't use add - set a key instead: stock[\"gold\"] = 10"), Host); return true; }
		if (!Expect(0, EType::Array, TEXT("an array"))) return true;
		if (!Reserve(1, F, I, Host)) return true;
		Args[0].Array->Items.Add(Args[1]);
		break;
	case ESwagBuiltin::Remove:
	{
		if (Args[0].Type == EType::Map) // stock.remove "gold": the key, not a value
		{
			if (!MapKeyOk(Args[1], F, I, Host)) return true;
			Result = FSwagValue::MakeBool(SwagMap::Remove(*Args[0].Array, Args[1]));
			break;
		}
		if (!Expect(0, EType::Array, TEXT("an array"))) return true;
		TArray<FSwagValue>& Items = Args[0].Array->Items;
		const int32 Found = Items.IndexOfByPredicate([&](const FSwagValue& V) { return V.Equals(Args[1]); });
		if (Found != INDEX_NONE) Items.RemoveAt(Found);
		Result = FSwagValue::MakeBool(Found != INDEX_NONE);
		break;
	}
	case ESwagBuiltin::Count:
		if (Args[0].Type == EType::String) Result = FSwagValue::MakeInt(Args[0].GetString().Len());
		else if (Args[0].Type == EType::Map) Result = FSwagValue::MakeInt(SwagMap::Num(*Args[0].Array));
		else if (Expect(0, EType::Array, TEXT("an array"))) Result = FSwagValue::MakeInt(Args[0].Array->Items.Num());
		else return true;
		break;
	case ESwagBuiltin::ToInt:
		if (Args[0].Type == EType::Int) Result = Args[0];
		else if (Args[0].Type == EType::Float) Result = FSwagValue::MakeInt(static_cast<int64>(Args[0].F));
		else if (Args[0].Type == EType::Bool) Result = FSwagValue::MakeInt(Args[0].B ? 1 : 0);
		else if (Args[0].Type == EType::String && Args[0].GetString().IsNumeric()) Result = FSwagValue::MakeInt(FCString::Atoi64(*Args[0].GetString()));
		else { Fail(F, I, FString::Printf(TEXT("Can't turn %s '%s' into an int"), *Args[0].Described(), *Args[0].ToString()), Host); return true; }
		break;
	case ESwagBuiltin::ToFloat:
		if (Args[0].IsNumber()) Result = FSwagValue::MakeFloat(Args[0].AsDouble());
		else if (Args[0].Type == EType::String && Args[0].GetString().IsNumeric()) Result = FSwagValue::MakeFloat(FCString::Atod(*Args[0].GetString()));
		else { Fail(F, I, FString::Printf(TEXT("Can't turn %s '%s' into a float"), *Args[0].Described(), *Args[0].ToString()), Host); return true; }
		break;
	case ESwagBuiltin::ToString:
		Result = FSwagValue::MakeString(Args[0].ToString());
		break;
	case ESwagBuiltin::DeltaTime:
		Result = FSwagValue::MakeFloat(LastDelta);
		break;
	case ESwagBuiltin::Copy:
		if (Args[0].IsHeap())
		{
			const FSwagArray& From = *Args[0].Array;
			FSwagArray* To = NewArray(TArray<FSwagValue>(From.Items), F, I, Host);
			if (!To) return true;
			To->Struct = From.Struct;
			To->bMap = From.bMap;
			To->Slots = From.Slots;
			Result = Args[0];
			Result.Array = To;
		}
		else
		{
			Result = Args[0]; // numbers, strings, devices: already copies
		}
		break;
	case ESwagBuiltin::Has:
		if (!Expect(0, EType::Map, TEXT("a map")) || !MapKeyOk(Args[1], F, I, Host)) return true;
		Result = FSwagValue::MakeBool(SwagMap::Find(*Args[0].Array, Args[1]) != nullptr);
		break;
	case ESwagBuiltin::Keys:
	case ESwagBuiltin::Values:
	{
		if (!Expect(0, EType::Map, TEXT("a map"))) return true;
		TArray<FSwagValue> Column;
		MapColumn(*Args[0].Array, static_cast<ESwagBuiltin>(I.B) == ESwagBuiltin::Keys ? 0 : 1, Column);
		FSwagArray* Array = NewArray(MoveTemp(Column), F, I, Host);
		if (!Array) return true;
		Result = FSwagValue::MakeArray(Array);
		break;
	}
	case ESwagBuiltin::Abs: case ESwagBuiltin::Min: case ESwagBuiltin::Max: case ESwagBuiltin::Clamp:
	case ESwagBuiltin::Round: case ESwagBuiltin::Floor: case ESwagBuiltin::Ceil:
	case ESwagBuiltin::Sqrt: case ESwagBuiltin::Pow: case ESwagBuiltin::Lerp:
	case ESwagBuiltin::Rgb: case ESwagBuiltin::Hsv:
	{
		FString Error;
		if (!MathBuiltin(static_cast<ESwagBuiltin>(I.B), Name, Args, Result, Error))
		{
			Fail(F, I, Error, Host);
			return true;
		}
		break;
	}
	default:
		break;
	}
	if (!bFailed) Finish();
	return true;
}

// ---- args ----------------------------------------------------------------------

namespace
{
	/** One word -> a value of the same type as Like (the arg's default). */
	bool ParseArgWord(const FString& Word, const FSwagValue& Like, FSwagValue& Out)
	{
		return SwagArgs::ParseWord(Word, Like.Type, Out);
	}

	const TCHAR* ArgTypeHint(const FSwagValue& Like)
	{
		return SwagArgs::TypeHint(Like.Type);
	}
}

bool SwagArgs::ParseWord(const FString& Word, FSwagValue::EType Type, FSwagValue& Out)
{
	switch (Type)
	{
	case EType::String:
		Out = FSwagValue::MakeString(Word);
		return true;
	case EType::Int:
	{
		if (Word.IsEmpty()) return false;
		for (int32 i = 0; i < Word.Len(); ++i)
		{
			if (!FChar::IsDigit(Word[i]) && !(i == 0 && Word[i] == TEXT('-') && Word.Len() > 1)) return false; // whole numbers only
		}
		Out = FSwagValue::MakeInt(FCString::Atoi64(*Word));
		return true;
	}
	case EType::Float:
		if (!Word.IsNumeric()) return false;
		Out = FSwagValue::MakeFloat(FCString::Atod(*Word));
		return true;
	case EType::Bool:
	{
		const FString W = Word.ToLower();
		if (W == TEXT("true") || W == TEXT("yes") || W == TEXT("on") || W == TEXT("1")) { Out = FSwagValue::MakeBool(true); return true; }
		if (W == TEXT("false") || W == TEXT("no") || W == TEXT("off") || W == TEXT("0")) { Out = FSwagValue::MakeBool(false); return true; }
		return false;
	}
	case EType::Color:
		return SwagColor::FromText(Word, Out);
	default:
		return false;
	}
}

const TCHAR* SwagArgs::TypeHint(FSwagValue::EType Type)
{
	switch (Type)
	{
	case EType::Int:   return TEXT("a whole number, like 5");
	case EType::Float: return TEXT("a number, like 2.5");
	case EType::Bool:  return TEXT("yes or no");
	case EType::Color: return TEXT("a color, like red or #ff8800");
	default:           return TEXT("text");
	}
}

bool SwagArgs::Bind(const FSwagProgram& Program, TConstArrayView<FString> Words, TArray<FSwagValue>& OutValues, FString& OutError)
{
	const TArray<FSwagArgSpec>& Args = Program.Args;
	OutValues.Reset();
	OutValues.SetNum(Args.Num()); // all null = all defaults
	TArray<uint8> Given; // per arg: set already? (uint8, not bool: TArray<bool> has no plain bool& to hand out on every platform)
	Given.SetNum(Args.Num());
	for (uint8& G : Given) G = 0;

	int32 NextPositional = 0;
	for (const FString& Word : Words)
	{
		// "name=value", if name is one of the args; otherwise the whole word is a plain value ("a=b" for a string arg)
		int32 Index = INDEX_NONE;
		FString Value = Word;
		int32 Eq = INDEX_NONE;
		if (Word.FindChar(TEXT('='), Eq) && Eq > 0)
		{
			const FString Name = Word.Left(Eq);
			for (int32 i = 0; i < Args.Num(); ++i)
			{
				if (Name.Equals(Args[i].Name.ToString(), ESearchCase::IgnoreCase)) Index = i;
			}
			if (Index != INDEX_NONE) Value = Word.RightChop(Eq + 1);
		}
		if (Index == INDEX_NONE)
		{
			while (NextPositional < Args.Num() && Given[NextPositional]) ++NextPositional; // skip ones already set by name
			if (NextPositional >= Args.Num())
			{
				OutError = Args.IsEmpty()
					? FString(TEXT("This program doesn't take any args"))
					: FString::Printf(TEXT("Too many args - it takes %d: %s"), Args.Num(), *Usage(Program));
				return false;
			}
			Index = NextPositional++;
		}

		const FSwagArgSpec& Arg = Args[Index];
		if (Given[Index])
		{
			OutError = FString::Printf(TEXT("'%s' was given twice"), *Arg.Name.ToString());
			return false;
		}
		if (!ParseArgWord(Value, Arg.Default, OutValues[Index]))
		{
			OutError = FString::Printf(TEXT("'%s' should be %s, but got \"%s\""), *Arg.Name.ToString(), ArgTypeHint(Arg.Default), *Value);
			return false;
		}
		Given[Index] = 1;
	}
	return true;
}

FString SwagArgs::Usage(const FSwagProgram& Program)
{
	FString Out;
	for (const FSwagArgSpec& Arg : Program.Args)
	{
		if (!Out.IsEmpty()) Out += TEXT(", ");
		const FString Shown = Arg.Default.Type == FSwagValue::EType::String ? TEXT("\"") + Arg.Default.ToString() + TEXT("\"") : Arg.Default.ToString();
		Out += FString::Printf(TEXT("%s: %s = %s"), *Arg.Name.ToString(), Arg.Default.TypeName(), *Shown);
	}
	return Out;
}
