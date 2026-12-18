#include "SwagCompiler.h"
#include "SwagBindings.h" // FSwagFunctionInfo, for device functions' types
#include "SwagAst.h"

namespace
{
const FSwagBuiltinInfo GBuiltins[] = {
	{ TEXT("print"),   0, -1 },
	{ TEXT("random"),  0, 2 },  // random() -> 0..1, random(min, max)
	{ TEXT("wait"),    1, 1 },  // wait 2s
	{ TEXT("assert"),  1, 2 },  // assert(x > 0, "x must be positive")
	{ TEXT("find"),    1, 1 },  // find("desk lamp") -> device or null
	{ TEXT("isValid"), 1, 1 },  // lamp.isValid
	{ TEXT("add"),     2, 2 },  // lights.add lamp
	{ TEXT("remove"),  2, 2 },  // lights.remove lamp
	{ TEXT("count"),   1, 1 },  // lights.count
	{ TEXT("int"),     1, 1 },
	{ TEXT("float"),   1, 1 },
	{ TEXT("string"),  1, 1 },
	{ TEXT("deltaTime"), 0, 0 }, // seconds since the last frame (use it in `when tick`)
	// math: ints stay ints where that makes sense, so min(2, 5) is 2, not 2.0
	{ TEXT("abs"),   1, 1 },
	{ TEXT("min"),   1, -1 }, // min(a, b, ...) or min(list)
	{ TEXT("max"),   1, -1 },
	{ TEXT("clamp"), 3, 3 },  // clamp(level, 0, 10)
	{ TEXT("round"), 1, 1 },  // -> int, halves away from zero
	{ TEXT("floor"), 1, 1 },  // -> int
	{ TEXT("ceil"),  1, 1 },  // -> int
	{ TEXT("sqrt"),  1, 1 },
	{ TEXT("pow"),   2, 2 },  // int ** non-negative int stays an int
	{ TEXT("lerp"),  3, 3 },  // lerp(from, to, t): t=0 -> from, t=1 -> to
	{ TEXT("copy"),  1, 1 },  // a new array, map or struct with the same contents (one level deep)
	// colors: names like red are values too (see SwagColor)
	{ TEXT("rgb"),   3, 4 },  // rgb(255, 120, 0): each 0 to 255, clamped; a 4th is alpha
	{ TEXT("hsv"),   3, 3 },  // hsv(hue 0-360, saturation 0-1, value 0-1): hsv(t * 360, 1, 1) is a rainbow
	// maps
	{ TEXT("has"),    2, 2 }, // stock.has "gold": is the key there (even when its value is... never: null removes it)
	{ TEXT("keys"),   1, 1 }, // a new array of the keys, in the order they were added
	{ TEXT("values"), 1, 1 }, // a new array of the values, same order
};
static_assert(sizeof(GBuiltins) / sizeof(GBuiltins[0]) == static_cast<size_t>(ESwagBuiltin::Num), "builtin table out of sync");

/** Edit distance where a swapped pair of letters counts as one edit (lmap -> lamp). Case-insensitive. */
int32 EditDistance(const FString& A, const FString& B)
{
	const int32 W = B.Len() + 1;
	TArray<int32> D;
	D.SetNum((A.Len() + 1) * W);
	auto At = [&D, W](int32 i, int32 j) -> int32& { return D[i * W + j]; };
	auto Same = [&A, &B](int32 i, int32 j) { return FChar::ToLower(A[i]) == FChar::ToLower(B[j]); };
	for (int32 i = 0; i <= A.Len(); ++i) At(i, 0) = i;
	for (int32 j = 0; j <= B.Len(); ++j) At(0, j) = j;
	for (int32 i = 1; i <= A.Len(); ++i)
	{
		for (int32 j = 1; j <= B.Len(); ++j)
		{
			At(i, j) = FMath::Min3(At(i - 1, j) + 1, At(i, j - 1) + 1, At(i - 1, j - 1) + (Same(i - 1, j - 1) ? 0 : 1));
			if (i > 1 && j > 1 && Same(i - 1, j - 2) && Same(i - 2, j - 1))
			{
				At(i, j) = FMath::Min(At(i, j), At(i - 2, j - 2) + 1);
			}
		}
	}
	return At(A.Len(), B.Len());
}

/** " - did you mean 'lamp'?" for the closest candidate within about one edit per three letters, else "". */
FString DidYouMean(const FString& Typed, const TArray<FString>& Candidates)
{
	const FString* Best = nullptr;
	int32 BestDistance = FMath::Max(1, Typed.Len() / 3) + 1;
	for (const FString& Candidate : Candidates)
	{
		if (Candidate.StartsWith(TEXT("#"))) continue; // compiler-made names
		const int32 Distance = EditDistance(Typed, Candidate);
		if (Distance < BestDistance)
		{
			BestDistance = Distance;
			Best = &Candidate;
		}
	}
	return Best ? FString::Printf(TEXT(" - did you mean '%s'?"), **Best) : FString();
}

TArray<FString> ToStrings(const TArray<FName>& Names)
{
	TArray<FString> Out;
	Out.Reserve(Names.Num());
	for (const FName& N : Names) Out.Add(N.ToString());
	return Out;
}

FString ArityMessage(const FString& Name, int32 Min, int32 Max, int32 Got)
{
	if (Max < 0) return FString::Printf(TEXT("%s needs at least %d argument%s, but got %d"), *Name, Min, Min == 1 ? TEXT("") : TEXT("s"), Got);
	if (Min == Max) return FString::Printf(TEXT("%s takes %d argument%s, but got %d"), *Name, Min, Min == 1 ? TEXT("") : TEXT("s"), Got);
	return FString::Printf(TEXT("%s takes %d to %d arguments, but got %d"), *Name, Min, Max, Got);
}

ESwagOp ToOp(ESwagBinary Op)
{
	switch (Op)
	{
	case ESwagBinary::Add: return ESwagOp::Add;
	case ESwagBinary::Sub: return ESwagOp::Sub;
	case ESwagBinary::Mul: return ESwagOp::Mul;
	case ESwagBinary::Div: return ESwagOp::Div;
	case ESwagBinary::Mod: return ESwagOp::Mod;
	case ESwagBinary::Eq:  return ESwagOp::Eq;
	case ESwagBinary::Ne:  return ESwagOp::Ne;
	case ESwagBinary::Lt:  return ESwagOp::Lt;
	case ESwagBinary::Le:  return ESwagOp::Le;
	case ESwagBinary::Gt:  return ESwagOp::Gt;
	default:               return ESwagOp::Ge;
	}
}

ESwagOp ToOp(ESwagAssignOp Op)
{
	switch (Op)
	{
	case ESwagAssignOp::Add: return ESwagOp::Add;
	case ESwagAssignOp::Sub: return ESwagOp::Sub;
	case ESwagAssignOp::Mul: return ESwagOp::Mul;
	case ESwagAssignOp::Div: return ESwagOp::Div;
	default:                 return ESwagOp::Mod;
	}
}

/** A written parameter as a description: its name, its type as text ("int", "Door", "any") and its value type. */
	FSwagParamInfo ParamInfo(const FSwagParam& Param)
{
	FSwagParamInfo Info;
	Info.Name = FName(*Param.Name);
	Info.TypeName = Param.Type.IsUntyped() ? FString(TEXT("any")) : Param.Type.ToString();
	if (!Param.Type.IsUntyped() && Param.Type.ArrayDims == 0 && !Param.Type.IsMap())
	{
		static const TPair<const TCHAR*, FSwagValue::EType> Prims[] = {
			{ TEXT("int"), FSwagValue::EType::Int }, { TEXT("float"), FSwagValue::EType::Float }, { TEXT("bool"), FSwagValue::EType::Bool },
			{ TEXT("string"), FSwagValue::EType::String }, { TEXT("color"), FSwagValue::EType::Color },
		};
		for (const auto& P : Prims) if (Param.Type.Name.Equals(P.Key, ESearchCase::IgnoreCase)) Info.Type = P.Value;
	}
	return Info;
}

bool IsDeclaration(ESwagStmt Kind)
{
	return Kind == ESwagStmt::Fn || Kind == ESwagStmt::When || Kind == ESwagStmt::Enum
		|| Kind == ESwagStmt::Import || Kind == ESwagStmt::Struct || Kind == ESwagStmt::Event;
}

/** Plain values allowed as parameter defaults: 3, -1.5, "hi", true, null */
bool ConstantValue(const FSwagExpr& E, FSwagValue& Out)
{
	switch (E.Kind)
	{
	case ESwagExpr::Int:    Out = FSwagValue::MakeInt(SwagCast<FSwagIntExpr>(E).Value); return true;
	case ESwagExpr::Float:  Out = FSwagValue::MakeFloat(SwagCast<FSwagFloatExpr>(E).Value); return true;
	case ESwagExpr::String: Out = FSwagValue::MakeString(SwagCast<FSwagStringExpr>(E).Value); return true;
	case ESwagExpr::Bool:   Out = FSwagValue::MakeBool(SwagCast<FSwagBoolExpr>(E).Value); return true;
	case ESwagExpr::Null:   Out = FSwagValue(); return true;
	case ESwagExpr::Name:   return SwagColor::FromName(SwagCast<FSwagNameExpr>(E).Name, Out); // c = red
	case ESwagExpr::Unary:
	{
		const FSwagUnaryExpr& U = SwagCast<FSwagUnaryExpr>(E);
		if (U.Op != ESwagUnary::Neg || !ConstantValue(*U.Operand, Out) || !Out.IsNumber()) return false;
		if (Out.Type == FSwagValue::EType::Int) Out.I = -Out.I;
		else Out.F = -Out.F;
		return true;
	}
	default:
		return false;
	}
}

/** Does this statement return on every path? (for functions that declare a return type) */
bool AlwaysReturns(const FSwagStmt& S)
{
	switch (S.Kind)
	{
	case ESwagStmt::Return:
		return true;
	case ESwagStmt::Block:
		return SwagCast<FSwagBlockStmt>(S).Body.ContainsByPredicate([](const FSwagStmtPtr& Child) { return AlwaysReturns(*Child); });
	case ESwagStmt::If:
	{
		const FSwagIfStmt& I = SwagCast<FSwagIfStmt>(S);
		return I.Else && AlwaysReturns(*I.Then) && AlwaysReturns(*I.Else);
	}
	default:
		return false;
	}
}

/**
 * What the compiler knows about a value's type.
 *
 * LEARN: gradual typing. Most values have a type the compiler can work out (3 is an int, "hi" a string, a
 * variable keeps the type it was first given). Some can't be known until the program runs - an untyped
 * parameter, `me` - and those are Dynamic: anything goes, checked when it runs, as before.
 *
 * bExact says the value is *certainly* that type at runtime, not just "should be". Only exact ints and floats
 * get the unchecked instructions (AddII...). Values from devices, struct fields and array items are known but not
 * exact (something outside the compiler's view could have put another type there), so storing one in an
 * int variable adds a CheckType - after which the variable is exact again.
 */
struct FType
{
	enum class EKind : uint8 { Dynamic, Null, Bool, Int, Float, String, Color, Device, Enum, Struct, Map };

	EKind Kind = EKind::Dynamic;
	FString Name;           // Enum and Struct: the type's name. Device: the type written (Lamp), or empty for any device
	int32 Dims = 0;         // int[] = 1
	bool bNullable = false; // may be null at runtime
	bool bExact = false;
	TSharedPtr<FType> Key, Value; // Map: map<Key, Value> (both always set)

	static FType MapOf(const FType& InKey, const FType& InValue)
	{
		FType T = Of(EKind::Map, false);
		T.Key = MakeShared<FType>(InKey);
		T.Value = MakeShared<FType>(InValue);
		T.Key->bNullable = T.Value->bNullable = false; // null is never a key, and storing null removes the key
		T.Key->bExact = T.Value->bExact = false;      // like array items: untyped code may have put anything there
		return T;
	}
	/** Could a value of type B go where A is, as far as the compiler can tell (either side unknown counts)? */
	static bool Compatible(const FType& A, const FType& B)
	{
		if (A.Kind == EKind::Dynamic || B.Kind == EKind::Dynamic) return A.IsDynamic() || B.IsDynamic() || A.Dims == B.Dims;
		return A.SameShape(B);
	}
	/** Types a map key can be (Dynamic: checked when it runs). */
	bool IsKeyType() const { return IsDynamic() || Is(EKind::String) || Is(EKind::Int) || Is(EKind::Bool) || Is(EKind::Enum) || Is(EKind::Device); }

	static FType Dyn() { return FType(); }
	static FType Of(EKind InKind, bool bInExact = true)
	{
		FType T;
		T.Kind = InKind;
		T.bExact = bInExact;
		T.bNullable = InKind == EKind::Null;
		return T;
	}
	static FType Named(EKind InKind, const FString& InName, bool bInExact = true)
	{
		FType T = Of(InKind, bInExact);
		T.Name = InName;
		return T;
	}

	bool IsDynamic() const { return Kind == EKind::Dynamic && Dims == 0; }
	bool IsArray() const { return Dims > 0; }
	bool IsMap() const { return Kind == EKind::Map && Dims == 0; }
	bool Is(EKind K) const { return Kind == K && Dims == 0; }
	bool IsNumber() const { return Is(EKind::Int) || Is(EKind::Float); }
	/** Ints, floats, bools and colors: values, never null unless a variable started as null. */
	bool IsPrimitive() const { return IsNumber() || Is(EKind::Bool) || Is(EKind::Color); }
	bool CanBeNull() const { return bNullable || !IsPrimitive(); }
	/** Safe for the unchecked instructions. */
	bool ExactInt() const { return Is(EKind::Int) && bExact && !bNullable; }
	bool ExactFloat() const { return Is(EKind::Float) && bExact && !bNullable; }

	/** An array of this: int -> int[] (an array value itself is never null). */
	FType ArrayOf() const
	{
		FType A = *this;
		++A.Dims;
		A.bNullable = false;
		A.bExact = false;
		return A;
	}

	FType Element() const
	{
		FType E = *this;
		--E.Dims;
		E.bNullable = false;
		E.bExact = false; // anything could have been put in the array through an untyped variable
		return E;
	}

	/** Same kind of value (ignoring exactness and null): what "can't change type" compares. */
	bool SameShape(const FType& O) const
	{
		if (Kind != O.Kind || Dims != O.Dims) return false;
		if (Kind == EKind::Device) return true; // device types aren't tracked yet: any device fits any device variable
		if (Kind == EKind::Map) return Compatible(*Key, *O.Key) && Compatible(*Value, *O.Value);
		return Name.IsEmpty() || O.Name.IsEmpty() || Name.Equals(O.Name, ESearchCase::IgnoreCase);
	}

	FString ToString() const
	{
		FString Out;
		switch (Kind)
		{
		case EKind::Dynamic: Out = Dims ? TEXT("value") : TEXT("any value"); break;
		case EKind::Null:    Out = TEXT("null"); break;
		case EKind::Bool:    Out = TEXT("bool"); break;
		case EKind::Int:     Out = TEXT("int"); break;
		case EKind::Float:   Out = TEXT("float"); break;
		case EKind::String:  Out = TEXT("string"); break;
		case EKind::Color:   Out = TEXT("color"); break;
		case EKind::Device:  Out = Name.IsEmpty() ? TEXT("device") : Name; break;
		case EKind::Enum:
		case EKind::Struct:  Out = Name; break;
		case EKind::Map:     Out = TEXT("map<") + Key->ToString() + TEXT(", ") + Value->ToString() + TEXT(">"); break;
		}
		for (int32 i = 0; i < Dims; ++i) Out += TEXT("[]");
		return Out;
	}

	/** "an int", "a string", "an int[]" - for messages */
	FString Described() const
	{
		const FString Text = ToString();
		if (Kind == EKind::Null && Dims == 0) return Text;
		const TCHAR First = FChar::ToLower(Text.IsEmpty() ? TEXT('x') : Text[0]);
		const bool bVowel = First == TEXT('a') || First == TEXT('e') || First == TEXT('i') || First == TEXT('o') || First == TEXT('u');
		return (bVowel ? TEXT("an ") : TEXT("a ")) + Text;
	}

	/** The runtime tag CheckType tests for. */
	FSwagValue::EType RuntimeType() const
	{
		if (Dims > 0) return FSwagValue::EType::Array;
		switch (Kind)
		{
		case EKind::Bool:   return FSwagValue::EType::Bool;
		case EKind::Int:    return FSwagValue::EType::Int;
		case EKind::Float:  return FSwagValue::EType::Float;
		case EKind::String: return FSwagValue::EType::String;
		case EKind::Color:  return FSwagValue::EType::Color;
		case EKind::Device: return FSwagValue::EType::Device;
		case EKind::Enum:   return FSwagValue::EType::Enum;
		case EKind::Struct: return FSwagValue::EType::Struct;
		case EKind::Map:    return FSwagValue::EType::Map;
		default:            return FSwagValue::EType::Null;
		}
	}
};

/** The static type of a constant (a literal, a color name, an enum value). */
FType TypeOfValue(const FSwagValue& V)
{
	using EKind = FType::EKind;
	switch (V.Type)
	{
	case FSwagValue::EType::Bool:   return FType::Of(EKind::Bool);
	case FSwagValue::EType::Int:    return FType::Of(EKind::Int);
	case FSwagValue::EType::Float:  return FType::Of(EKind::Float);
	case FSwagValue::EType::String: return FType::Of(EKind::String);
	case FSwagValue::EType::Color:  return FType::Of(EKind::Color);
	case FSwagValue::EType::Device: return FType::Of(EKind::Device);
	case FSwagValue::EType::Enum:   return FType::Named(EKind::Enum, V.GetOwner().ToString());
	case FSwagValue::EType::Null:   return FType::Of(EKind::Null);
	default:                        return FType::Dyn();
	}
}

/**
 * Walks the tree and emits bytecode, resolving every name:
 *   local (innermost block first) -> global -> device -> function -> builtin.
 * Pass 1 hoists top-level variables, args, functions and enums, so order in the file doesn't matter for them.
 */
class FCodegen
{
public:
	FCodegen(const ISwagSchema& InSchema, TArray<FSwagDiagnostic>& InDiags, const ISwagFileSystem* InFiles, const FSwagDialect& InDialect)
		: Schema(InSchema), Diags(InDiags), Files(InFiles), Dialect(InDialect) {}

	TSharedRef<FSwagProgram> Run(const FSwagAst& Ast, const FString& FilePath)
	{
		FModule& Main = *Modules.Add_GetRef(MakeUnique<FModule>());
		FString Error;
		if (!FilePath.IsEmpty() && SwagPath::Normalize(FilePath, Main.Path, &Error)) LoadStack.Add(Main.Path);
		BindImports(Ast);
		DeclareTopLevel(Ast);
		P->Regions.Add({ 0, TEXT("the main code") });

		for (const FSwagStmtPtr& S : Ast.Statements) // for the endless-loop warning below
		{
			if (S->Kind != ESwagStmt::When) continue;
			const FSwagWhenStmt& W = SwagCast<FSwagWhenStmt>(*S);
			if (W.Device.IsEmpty() && FName(*W.Event) == SwagEvents::Begin) { BeginLine = W.Span.Line; break; }
		}

		for (int32 i = 0; i < Ast.Statements.Num(); ++i)
		{
			const FSwagStmt& S = *Ast.Statements[i];
			if (IsDeclaration(S.Kind)) continue;
			CurrentTop = i;
			Stmt(S);
		}
		CurrentTop = INDEX_NONE;
		Emit({}, ESwagOp::Halt);
		P->MainFrameSize = FMath::Max(1, MaxTop);

		for (const FSwagStmtPtr& S : Ast.Statements)
		{
			if (S->Kind == ESwagStmt::When) Handler(SwagCast<FSwagWhenStmt>(*S));
		}
		for (int32 i = 0; i < Callables.Num(); ++i)
		{
			TGuardValue<int32> InModule(Cur, CallableModule[i]);
			Callable(i);
		}

		for (const TPair<FString, FGlobal>& G : Globals)
		{
			if (!G.Value.bRead) Warn(G.Value.Span, UnusedMessage(G.Key));
		}
		return P;
	}

private:
	struct FGlobal
	{
		int32 Slot;
		int32 DeclIndex;   // top-level statement that first gives it a value
		FSwagSpan Span;
		bool bRead = false;
		FType Type;        // decided by the first value it's given in the code compiled so far
		bool bTypeSet = false;
	};

	struct FLocal
	{
		FString Name;
		int32 Depth = 0;
		FSwagSpan Span;
		bool bRead = false;
		bool bWarnUnused = true;
		FType Type;
	};

	enum class EFrame : uint8 { Main, Handler, Function };

	/**
	 * One file: the main program, or a library pulled in by import/include. Each has its own scope,
	 * so a library's helpers don't leak into the files that use it.
	 */
	struct FModule
	{
		FString Path;                                       // "/lib/blink.swag" (the main file's, or empty)
		bool bLibrary = false;
		FSwagSpan ReportSpan;                               // a library's errors show at this import line in the main file
		TMap<FString, int32> Functions;                     // callable here by plain name: its own + included ones
		TMap<FString, const FSwagEnumStmt*> Enums;
		TMap<FString, FString> IncludedFunctions;           // name -> file it was included from (for clash messages)
		TMap<FString, FString> IncludedEnums;
		TMap<FString, int32> Aliases;                       // import name -> module
		TMap<FString, int32> ExportFunctions;               // its own, minus _private ones
		TMap<FString, const FSwagEnumStmt*> ExportEnums;
		TMap<FString, int32> Structs;                       // name -> index into P->Structs / StructInfos
		TMap<FString, FString> IncludedStructs;
		TMap<FString, int32> ExportStructs;
	};

	/** What the compiler knows about a struct beyond its runtime shape. */
	struct FStructInfo
	{
		const FSwagStructStmt* Decl = nullptr;
		int32 Module = 0;
		bool bResolved = false;
		struct FDefault
		{
			FSwagValue Value;
			bool bFreshArray = false;  // starts as its own new [] (one constant array would be shared by every struct)
			bool bFreshMap = false;    // starts as its own new [:]
		};
		TArray<FDefault> Defaults;    // one per field
		TArray<FType> FieldTypes;     // one per field (Dynamic where none is written)
	};

	const ISwagSchema& Schema;
	TArray<FSwagDiagnostic>& Diags;
	const ISwagFileSystem* Files;
	FSwagDialect Dialect;
	TSharedRef<FSwagProgram> P = MakeShared<FSwagProgram>();
	TMap<FString, FGlobal> Globals;             // the main file's; names are case-insensitive, like devices and keywords
	TArray<const FSwagStmt*> Callables;         // Fn statements, parallel to P->Functions
	TArray<int32> CallableModule;               // which module each callable belongs to
	TArray<TUniquePtr<FModule>> Modules;        // [0] is the main file
	TArray<TUniquePtr<FSwagAst>> LibraryAsts;   // keeps libraries' trees alive while compiling
	TMap<FString, int32> Loaded;                // path -> module (INDEX_NONE if it failed), so each file loads once
	TArray<FString> LoadStack;                  // files being loaded right now, for circular-import errors
	int32 Cur = 0;                              // the module being compiled
	TArray<FStructInfo> StructInfos;            // parallel to P->Structs
	TMap<FString, const FSwagEventStmt*> Events; // this script's own events (event opened(...))
	TMap<FString, TSharedPtr<FSwagTypeInfo>> TypeInfos; // TypeInfoOf's answers (null: the game doesn't know it)

	/** An enclosing loop, for break/continue. Their jumps are filled in once the loop knows where those go. */
	struct FLoop
	{
		int32 BodyLocals = 0;      // locals that existed when the body started; break/continue drop any newer ones
		TArray<int32> Breaks;      // jumps to the loop's exit
		TArray<int32> Continues;   // jumps to where the next round starts
	};
	TArray<FLoop> Loops;
	TArray<FLocal> Locals;                      // current frame; index == stack slot from frame base
	int32 ScopeDepth = 0;                       // 0 only for top-level main code, where new names are globals
	int32 Top = 0;                              // next free register (see Alloc)
	int32 MaxTop = 0;                           // most registers in use at once in this frame: its FrameSize
	int32 CurrentTop = INDEX_NONE;              // top-level statement being compiled (main code only)
	int32 BeginLine = 0;                        // line of the first `on begin`, 0 if none
	EFrame Frame = EFrame::Main;
	const FSwagFnStmt* CurrentFn = nullptr;

	// ---- helpers -----------------------------------------------------------

	FModule& Mod() { return *Modules[Cur]; }
	const FModule& Mod() const { return *Modules[Cur]; }
	bool InLibrary() const { return Mod().bLibrary; }

	void Error(const FSwagSpan& Span, FString Message)
	{
		if (InLibrary()) // reported at the import line, pointing into the library
		{
			Diags.Add({ Mod().ReportSpan, FString::Printf(TEXT("In %s line %d: %s"), *Mod().Path, Span.Line, *Message), ESwagSeverity::Error });
			return;
		}
		Diags.Add({ Span, MoveTemp(Message), ESwagSeverity::Error });
	}
	void Warn(const FSwagSpan& Span, FString Message)
	{
		if (!InLibrary()) Diags.Add({ Span, MoveTemp(Message), ESwagSeverity::Warning }); // a library's warnings are its author's business
	}
	int32 Emit(const FSwagSpan& Span, ESwagOp Op, int32 A = 0, int32 B = 0, int32 C = 0) { return P->Code.Add({ Op, A, B, C, Span.Line }); }
	int32 AddConst(FSwagValue V) { return P->Constants.Add(MoveTemp(V)); }
	int32 AddName(const FString& Name) { return P->Names.AddUnique(FName(*Name)); }
	/** Points the jump at At here. INDEX_NONE (a condition known to be true: no jump was needed) is fine. */
	void Patch(int32 At) { if (At != INDEX_NONE) P->Code[At].A = P->Code.Num(); }

	// ---- registers ---------------------------------------------------------
	// LEARN: registers are the call's stack slots, handed out like a stack: locals first (a local *is* its
	// register), temporaries above them, freed in reverse order. So at the start of every statement Top equals
	// the number of locals, and the most registers ever in use at once is the frame's size.

	int32 Alloc()
	{
		const int32 Reg = Top++;
		MaxTop = FMath::Max(MaxTop, Top);
		return Reg;
	}
	void FreeTo(int32 Mark) { Top = Mark; }
	/** The RK operand for constant Index. */
	static int32 K(int32 Index) { return -1 - Index; }
	int32 KValue(FSwagValue V) { return K(AddConst(MoveTemp(V))); }

	/** Where a call writing to Dst should put its arguments: at Dst itself if it's the newest temporary (no copy after). */
	int32 CallBase(int32 Dst)
	{
		return Dst == Top - 1 && Dst >= Locals.Num() ? Dst : Alloc();
	}
	/** After a call at Base: its result into Dst, and its temporaries freed. */
	void FinishCall(const FSwagSpan& Span, int32 Base, int32 Dst)
	{
		if (Base != Dst) Emit(Span, ESwagOp::Move, Dst, Base);
		FreeTo(Base == Dst ? Dst + 1 : Base);
	}
	bool IsDeviceName(const FString& Name) const { return !InLibrary() && Schema.HasDevice(FName(*Name)); } // libraries take devices as parameters
	bool IsVariable(const FString& Name) const { return FindLocal(Name) != INDEX_NONE || (!InLibrary() && Globals.Contains(Name)); }
	void WarnIfColor(const FString& Name, const FSwagSpan& Span)
	{
		FSwagValue Unused;
		if (SwagColor::FromName(Name, Unused))
		{
			Warn(Span, FString::Printf(TEXT("'%s' is also a color - this variable hides it, so '%s' means the variable from here on"), *Name, *Name));
		}
	}
	static FString UnusedMessage(const FString& Name) { return FString::Printf(TEXT("'%s' is set but never used - is the name a typo?"), *Name); }

	int32 FindLocal(const FString& Name) const
	{
		for (int32 i = Locals.Num() - 1; i >= 0; --i)
		{
			if (Locals[i].Name == Name) return i;
		}
		return INDEX_NONE;
	}

	FGlobal* FindGlobal(const FString& Name, const FSwagSpan& Span, bool bForRead)
	{
		FGlobal* G = InLibrary() ? nullptr : Globals.Find(Name);
		if (G && bForRead)
		{
			G->bRead = true;
			if (CurrentTop != INDEX_NONE && G->DeclIndex >= CurrentTop)
			{
				Error(Span, FString::Printf(TEXT("'%s' is used before it's given a value - move that line above this one"), *Name));
			}
		}
		return G;
	}

	TArray<FString> NameCandidates() const
	{
		TArray<FString> Out;
		for (const FLocal& L : Locals) Out.Add(L.Name);
		if (!InLibrary())
		{
			for (const TPair<FString, FGlobal>& G : Globals) Out.Add(G.Key);
			TArray<FName> Devices;
			Schema.DeviceNames(Devices);
			Out.Append(ToStrings(Devices));
		}
		Out.Append(FunctionCandidates());
		SwagColor::Names(Out);
		return Out;
	}

	TArray<FString> FunctionCandidates() const
	{
		TArray<FString> Out;
		Mod().Functions.GenerateKeyArray(Out);
		for (const FSwagBuiltinInfo& B : GBuiltins) Out.Add(B.Name);
		return Out;
	}

	// ---- top level ---------------------------------------------------------

	void DeclareTopLevel(const FSwagAst& Ast)
	{
		for (int32 i = 0; i < Ast.Statements.Num(); ++i)
		{
			const FSwagStmt& S = *Ast.Statements[i];
			switch (S.Kind)
			{
			case ESwagStmt::Var:
			{
				const FSwagVarStmt& V = SwagCast<FSwagVarStmt>(S);
				// An arg has its value before any line runs, so reading it anywhere is fine (no "used before" check)
				DeclareGlobal(V.Name, V.Span, V.bArg ? INDEX_NONE : i, true);
				if (V.bArg) DeclareArg(V);
				break;
			}
			case ESwagStmt::Assign:
			{
				const FSwagAssignStmt& A = SwagCast<FSwagAssignStmt>(S);
				if (A.Op == ESwagAssignOp::Set && A.Target->Kind == ESwagExpr::Name && !IsDeviceName(SwagCast<FSwagNameExpr>(*A.Target).Name))
				{
					DeclareGlobal(SwagCast<FSwagNameExpr>(*A.Target).Name, A.Span, i, false); // first use declares it
				}
				break;
			}
			case ESwagStmt::Fn:
				DeclareCallable(S);
				break;
			case ESwagStmt::Enum:
				DeclareEnum(SwagCast<FSwagEnumStmt>(S));
				break;
			case ESwagStmt::Struct:
				DeclareStruct(SwagCast<FSwagStructStmt>(S));
				break;
			case ESwagStmt::Event:
				DeclareEvent(SwagCast<FSwagEventStmt>(S));
				break;
			default:
				break;
			}
		}
	}

	/** event opened(Entity by): the main file only (a library has no device of its own to announce things). */
	void DeclareEvent(const FSwagEventStmt& E)
	{
		if (InLibrary()) { Error(E.Span, TEXT("Libraries can't declare events - declare them in the script whose device announces them")); return; }
		if (Events.Contains(E.Name)) { Error(E.Span, FString::Printf(TEXT("There's already an event called '%s'"), *E.Name)); return; }
		TSet<FString> Seen;
		for (const FSwagParam& Param : E.Params)
		{
			if (Param.Default) Error(Param.Span, TEXT("An event's values can't have defaults - every emit gives them all"));
			if (Seen.Contains(Param.Name)) Error(Param.Span, FString::Printf(TEXT("event %s has two values called '%s'"), *E.Name, *Param.Name));
			Seen.Add(Param.Name);
			CheckKnownType(Param.Type, Param.Span);
		}
		Events.Add(E.Name, &E);
	}

	/** Structs share their name space with functions: Plant("fern") makes one, so a function can't also be called Plant. */
	void DeclareStruct(const FSwagStructStmt& St)
	{
		const FString* From = Mod().IncludedStructs.Find(St.Name);
		if (!From) From = Mod().IncludedFunctions.Find(St.Name);
		if (From)
		{
			Error(St.Span, FString::Printf(TEXT("There's already something called '%s' (from %s)"), *St.Name, **From));
			return;
		}
		if (Mod().Structs.Contains(St.Name)) { Error(St.Span, FString::Printf(TEXT("There's already a struct called '%s'"), *St.Name)); return; }
		if (Mod().Functions.Contains(St.Name) || Swag::FindBuiltin(St.Name) != INDEX_NONE)
		{
			Error(St.Span, FString::Printf(TEXT("There's already a function called '%s'"), *St.Name));
			return;
		}
		if (Mod().Enums.Contains(St.Name)) { Error(St.Span, FString::Printf(TEXT("There's already an enum called '%s'"), *St.Name)); return; }
		if (St.Fields.IsEmpty()) Error(St.Span, FString::Printf(TEXT("%s needs at least one field"), *St.Name));

		FSwagStructType Type;
		Type.Name = FName(*St.Name);
		for (const FSwagField& Field : St.Fields)
		{
			if (Type.FieldIndex(FName(*Field.Name)) != INDEX_NONE)
			{
				Error(Field.Span, FString::Printf(TEXT("%s has two fields called '%s'"), *St.Name, *Field.Name));
			}
			Type.Fields.Add(FName(*Field.Name));
		}
		const int32 Index = P->Structs.Add(MoveTemp(Type));
		FStructInfo& Info = StructInfos.AddDefaulted_GetRef();
		Info.Decl = &St;
		Info.Module = Cur;
		Mod().Structs.Add(St.Name, Index);
	}

	/** Field defaults, worked out the first time the struct is made (so enums declared later in the file work). */
	void ResolveStructDefaults(int32 Index)
	{
		FStructInfo& Info = StructInfos[Index];
		if (Info.bResolved) return;
		Info.bResolved = true;
		TGuardValue<int32> InModule(Cur, Info.Module);
		for (const FSwagField& Field : Info.Decl->Fields)
		{
			FSwagValue Value; // null
			bool bFresh = false, bFreshMap = false;
			if (Field.Default)
			{
				const FSwagExpr& D = *Field.Default;
				if (D.Kind == ESwagExpr::Array && SwagCast<FSwagArrayExpr>(D).Items.IsEmpty())
				{
					bFresh = true;
				}
				else if (D.Kind == ESwagExpr::Map && SwagCast<FSwagMapExpr>(D).Keys.IsEmpty())
				{
					bFresh = bFreshMap = true;
				}
				else if (!ConstantValue(D, Value) && !EnumConstant(D, Value))
				{
					Error(Field.Span, TEXT("A field's default must be a plain value (3, \"hi\", true), an enum value, [] or [:]"));
				}
			}
			else if (Field.Type.ArrayDims > 0)
			{
				bFresh = true; // int[] scores starts as []
			}
			else if (Field.Type.IsMap() || (Field.Type.IsSet() && Field.Type.Name.Equals(TEXT("map"), ESearchCase::IgnoreCase)))
			{
				bFresh = bFreshMap = true; // map<string, int> stock starts as [:]
			}
			else if (Field.Type.Name.Equals(TEXT("int"), ESearchCase::IgnoreCase)) Value = FSwagValue::MakeInt(0);
			else if (Field.Type.Name.Equals(TEXT("float"), ESearchCase::IgnoreCase)) Value = FSwagValue::MakeFloat(0.0);
			else if (Field.Type.Name.Equals(TEXT("bool"), ESearchCase::IgnoreCase)) Value = FSwagValue::MakeBool(false);
			else if (Field.Type.Name.Equals(TEXT("string"), ESearchCase::IgnoreCase)) Value = FSwagValue::MakeString(FString());
			else if (Field.Type.Name.Equals(TEXT("color"), ESearchCase::IgnoreCase)) Value = FSwagValue::MakeColor(0, 0, 0);

			FType Type = Field.Type.IsUntyped() ? FType::Dyn() : DeclaredType(Field.Type);
			if (Field.Default && !bFresh)
			{
				CheckFits(Type, TypeOfValue(Value), Field.Span, Quoted(Field.Name));
				if (Type.Is(FType::EKind::Float) && Value.Type == FSwagValue::EType::Int) Value = FSwagValue::MakeFloat(static_cast<double>(Value.I));
			}
			if (Field.Type.IsUntyped() && Field.Default && !bFresh) Type = TypeOfValue(Value); // float water = 1.0 or water = 1.0: same
			if (Type.Is(FType::EKind::Null)) Type = FType::Dyn();
			Info.FieldTypes.Add(Type);
			if (Field.Type.IsUntyped() && bFreshMap) Type = FType::MapOf(FType::Dyn(), FType::Dyn());
			Info.Defaults.Add({ MoveTemp(Value), bFresh && !bFreshMap, bFreshMap });
		}
	}

	/** Mode.Off as a constant (for field defaults). */
	bool EnumConstant(const FSwagExpr& E, FSwagValue& Out) const
	{
		if (E.Kind != ESwagExpr::Method) return false;
		const FSwagMethodExpr& M = SwagCast<FSwagMethodExpr>(E);
		if (!M.Args.IsEmpty() || M.Target->Kind != ESwagExpr::Name) return false;
		const FSwagEnumStmt* const* Enum = Mod().Enums.Find(SwagCast<FSwagNameExpr>(*M.Target).Name);
		if (!Enum) return false;
		const FString* Member = (*Enum)->Members.FindByPredicate([&M](const FString& V) { return V.Equals(M.Method, ESearchCase::IgnoreCase); });
		if (!Member) return false;
		Out = FSwagValue::MakeEnum(FName(*(*Enum)->Name), FName(**Member));
		return true;
	}

	/** Plant("fern") - values fill fields in order; the rest get their defaults. */
	FType EmitNewStruct(int32 Index, const FSwagSpan& Span, const TArray<FSwagExprPtr>& Args, const FSwagExpr* Receiver, int32 Dst)
	{
		ResolveStructDefaults(Index);
		const FSwagStructType& Type = P->Structs[Index];
		const int32 Given = Args.Num() + (Receiver ? 1 : 0);
		if (Given > Type.Fields.Num())
		{
			Error(Span, FString::Printf(TEXT("%s has %d field%s, but got %d values"),
				*Type.Name.ToString(), Type.Fields.Num(), Type.Fields.Num() == 1 ? TEXT("") : TEXT("s"), Given));
		}
		const int32 First = Top; // one register per field, in order
		const FStructInfo& Info = StructInfos[Index];
		auto Field = [&](const FSwagExpr& Value, int32 FieldIndex)
		{
			const FType Got = Expr(Value, Alloc());
			if (Info.FieldTypes.IsValidIndex(FieldIndex))
			{
				CheckFits(Info.FieldTypes[FieldIndex], Got, Value.Span, FString::Printf(TEXT("%s's '%s'"), *Type.Name.ToString(), *Type.Fields[FieldIndex].ToString()));
				if (Info.FieldTypes[FieldIndex].Is(FType::EKind::Float) && Got.Is(FType::EKind::Int)) Emit(Value.Span, ESwagOp::IntToFloat, Top - 1);
			}
		};
		int32 Placed = 0;
		if (Receiver) Field(*Receiver, Placed++);
		for (const FSwagExprPtr& Arg : Args) Field(*Arg, Placed++);
		for (int32 i = Given; i < Type.Fields.Num(); ++i)
		{
			const int32 Reg = Alloc();
			if (Info.Defaults[i].bFreshArray) Emit(Span, ESwagOp::MakeArray, Reg, Reg, 0);
			else if (Info.Defaults[i].bFreshMap) Emit(Span, ESwagOp::MakeMap, Reg, Reg, 0);
			else Emit(Span, ESwagOp::LoadK, Reg, AddConst(Info.Defaults[i].Value));
		}
		Emit(Span, ESwagOp::MakeStruct, Dst, Index, First);
		FreeTo(First);
		return FType::Named(FType::EKind::Struct, Type.Name.ToString());
	}

	void DeclareEnum(const FSwagEnumStmt& E)
	{
		if (const FString* From = Mod().IncludedEnums.Find(E.Name))
		{
			Error(E.Span, FString::Printf(TEXT("There's already an enum called '%s' (from %s)"), *E.Name, **From));
		}
		else if (Mod().Enums.Contains(E.Name))
		{
			Error(E.Span, FString::Printf(TEXT("There's already an enum called '%s'"), *E.Name));
		}
		else
		{
			Mod().Enums.Add(E.Name, &E);
		}
		for (int32 m = 0; m < E.Members.Num(); ++m)
		{
			for (int32 n = 0; n < m; ++n)
			{
				if (E.Members[n] == E.Members[m]) Error(E.Span, FString::Printf(TEXT("%s lists '%s' twice"), *E.Name, *E.Members[m]));
			}
		}
	}

	// ---- import / include ----------------------------------------------------

	/** Loads every import/include at the top of this file and makes its names usable here. */
	void BindImports(const FSwagAst& Ast)
	{
		for (const FSwagStmtPtr& S : Ast.Statements)
		{
			if (S->Kind != ESwagStmt::Import) continue;
			const FSwagImportStmt& I = SwagCast<FSwagImportStmt>(*S);
			FString Path;
			if (!ResolveImport(I, Path)) continue;
			const int32 Lib = LoadModule(Path, InLibrary() ? Mod().ReportSpan : I.Span);
			if (Lib == INDEX_NONE) continue;
			const FModule& L = *Modules[Lib];

			if (!I.bInclude)
			{
				const int32* Existing = Mod().Aliases.Find(I.Alias);
				if (Existing && *Existing != Lib)
				{
					Error(I.Span, FString::Printf(TEXT("'%s' already names another import - give this one a different name, like: import %s as other"),
						*I.Alias, *I.Path.Replace(TEXT("/"), TEXT("."))));
				}
				else if (!Existing)
				{
					Mod().Aliases.Add(I.Alias, Lib);
				}
				continue;
			}
			// include: the library's names come in directly
			for (const TPair<FString, int32>& Fn : L.ExportFunctions)
			{
				if (const FString* From = Mod().IncludedFunctions.Find(Fn.Key))
				{
					if (*From != L.Path) Error(I.Span, FString::Printf(TEXT("'%s' is in both %s and %s - use import for one of them instead"), *Fn.Key, **From, *L.Path));
					continue;
				}
				Mod().Functions.Add(Fn.Key, Fn.Value);
				Mod().IncludedFunctions.Add(Fn.Key, L.Path);
			}
			for (const TPair<FString, const FSwagEnumStmt*>& E : L.ExportEnums)
			{
				if (const FString* From = Mod().IncludedEnums.Find(E.Key))
				{
					if (*From != L.Path) Error(I.Span, FString::Printf(TEXT("The enum '%s' is in both %s and %s - use import for one of them instead"), *E.Key, **From, *L.Path));
					continue;
				}
				Mod().Enums.Add(E.Key, E.Value);
				Mod().IncludedEnums.Add(E.Key, L.Path);
			}
			for (const TPair<FString, int32>& St : L.ExportStructs)
			{
				if (const FString* From = Mod().IncludedStructs.Find(St.Key))
				{
					if (*From != L.Path) Error(I.Span, FString::Printf(TEXT("The struct '%s' is in both %s and %s - use import for one of them instead"), *St.Key, **From, *L.Path));
					continue;
				}
				Mod().Structs.Add(St.Key, St.Value);
				Mod().IncludedStructs.Add(St.Key, L.Path);
			}
		}
	}

	/** lib.blink / "lib/blink" -> the file on the disk: next to this file first, then in /lib. */
	bool ResolveImport(const FSwagImportStmt& I, FString& OutPath)
	{
		if (!Files)
		{
			Error(I.Span, TEXT("Imports need the computer's disk, and there isn't one here"));
			return false;
		}
		FString Relative = I.Path;
		if (!I.bInclude || !Relative.EndsWith(TEXT(".swag"))) Relative += TEXT(".swag");

		TArray<FString> Tried;
		FString BadPath;
		auto Try = [&](const FString& Candidate)
		{
			FString Normalized, Why;
			if (!SwagPath::Normalize(Candidate, Normalized, &Why))
			{
				if (BadPath.IsEmpty()) BadPath = Why;
				return false;
			}
			Tried.AddUnique(Normalized);
			if (!Files->Exists(Normalized)) return false;
			OutPath = Normalized;
			return true;
		};
		if (Relative.StartsWith(TEXT("/")))
		{
			if (Try(Relative)) return true;
		}
		else if (Try(Folder(Mod().Path) + TEXT("/") + Relative) || Try(TEXT("/lib/") + Relative))
		{
			return true;
		}
		Error(I.Span, Tried.IsEmpty()
			? FString::Printf(TEXT("Can't use '%s' as a library path: %s"), *I.Path, *BadPath)
			: FString::Printf(TEXT("Can't find the library %s (looked for %s)"), *I.Path, *FString::Join(Tried, TEXT(" and "))));
		return false;
	}

	static FString Folder(const FString& Path) // "/lib/blink.swag" -> "/lib", "/main.swag" -> ""
	{
		for (int32 i = Path.Len() - 1; i >= 0; --i)
		{
			if (Path[i] == TEXT('/')) return Path.Left(i);
		}
		return FString();
	}

	/** Parses a library once, binds its own imports, declares its functions and enums. INDEX_NONE if it has errors. */
	int32 LoadModule(const FString& Path, const FSwagSpan& ReportSpan)
	{
		if (const int32 At = LoadStack.IndexOfByKey(Path); At != INDEX_NONE)
		{
			FString Chain;
			for (int32 i = At; i < LoadStack.Num(); ++i) Chain += LoadStack[i] + TEXT(" -> ");
			Error(ReportSpan, FString::Printf(TEXT("Circular import: %s%s - libraries can't import each other in a loop"), *Chain, *Path));
			return INDEX_NONE;
		}
		if (const int32* Found = Loaded.Find(Path)) return *Found;

		FString Text, ReadError;
		if (!Files->Read(Path, Text, ReadError))
		{
			Error(ReportSpan, ReadError);
			Loaded.Add(Path, INDEX_NONE);
			return INDEX_NONE;
		}

		const int32 Index = Modules.Add(MakeUnique<FModule>());
		FModule& M = *Modules[Index];
		M.Path = Path;
		M.bLibrary = true;
		M.ReportSpan = ReportSpan;
		TGuardValue<int32> InModule(Cur, Index);

		TArray<FSwagDiagnostic> SyntaxErrors;
		const FSwagAst& Ast = *LibraryAsts.Add_GetRef(MakeUnique<FSwagAst>(Swag::Parse(Text, Dialect, SyntaxErrors)));
		if (!SyntaxErrors.IsEmpty())
		{
			for (const FSwagDiagnostic& D : SyntaxErrors) Error(D.Span, D.Message);
			Loaded.Add(Path, INDEX_NONE);
			return INDEX_NONE;
		}

		LoadStack.Add(Path);
		BindImports(Ast);
		DeclareLibrary(Ast);
		LoadStack.Pop();

		for (const TPair<FString, int32>& Fn : M.Functions)
		{
			if (!M.IncludedFunctions.Contains(Fn.Key) && !Fn.Key.StartsWith(TEXT("_"))) M.ExportFunctions.Add(Fn.Key, Fn.Value);
		}
		for (const TPair<FString, const FSwagEnumStmt*>& E : M.Enums)
		{
			if (!M.IncludedEnums.Contains(E.Key) && !E.Key.StartsWith(TEXT("_"))) M.ExportEnums.Add(E.Key, E.Value);
		}
		for (const TPair<FString, int32>& St : M.Structs)
		{
			if (!M.IncludedStructs.Contains(St.Key) && !St.Key.StartsWith(TEXT("_"))) M.ExportStructs.Add(St.Key, St.Value);
		}
		Loaded.Add(Path, Index);
		return Index;
	}

	/** A library holds functions and enums only: nothing runs when it loads, and it has no handlers, args or globals. */
	void DeclareLibrary(const FSwagAst& Ast)
	{
		for (const FSwagStmtPtr& S : Ast.Statements)
		{
			switch (S->Kind)
			{
			case ESwagStmt::Fn:     DeclareCallable(*S); break;
			case ESwagStmt::Enum:   DeclareEnum(SwagCast<FSwagEnumStmt>(*S)); break;
			case ESwagStmt::Struct: DeclareStruct(SwagCast<FSwagStructStmt>(*S)); break;
			case ESwagStmt::Import: break;
			case ESwagStmt::When:
				Error(S->Span, TEXT("Libraries can't have when handlers - only functions, structs and enums"));
				break;
			case ESwagStmt::Event:
				Error(S->Span, TEXT("Libraries can't declare events - declare them in the script whose device announces them"));
				break;
			default:
				Error(S->Span, TEXT("Libraries only hold functions, structs and enums - code outside a function would run when the library loads, and libraries don't do that"));
				break;
			}
		}
	}

	void DeclareGlobal(const FString& Name, FSwagSpan Span, int32 Index, bool bExplicit)
	{
		if (Globals.Contains(Name))
		{
			if (bExplicit) Error(Span, FString::Printf(TEXT("'%s' already exists - change it with: %s is ..."), *Name, *Name));
			return;
		}
		WarnIfColor(Name, Span);
		Globals.Add(Name, FGlobal{ P->Globals.Add(Name), Index, Span });
	}

	/**
	 * arg int brightness = 0: a global the runner fills in before the first line runs (FSwagArgSpec).
	 * The default must be a plain value: it's shown in help, and it says what type the arg is when no type is written.
	 */
	void DeclareArg(const FSwagVarStmt& V)
	{
		if (!V.Init && !V.Type.IsSet()) return; // the parser already asked for a type or a default
		const FType Declared = V.Type.IsUntyped() ? FType::Dyn() : TypeFromRef(V.Type);
		FSwagArgSpec Spec;
		Spec.Name = FName(*V.Name);

		if (Declared.Is(FType::EKind::Device)) // arg Door door / arg Entity target: picked in the editor, null until then
		{
			CheckKnownType(V.Type, V.Span);
			FSwagValue Default;
			if (V.Init && (!ConstantValue(*V.Init, Default) || !Default.IsNull()))
			{
				Error(V.Init->Span, FString::Printf(TEXT("A device arg starts as null - leave the default out: arg %s %s"), *V.Type.ToString(), *V.Name));
				return;
			}
			Spec.Type = FSwagValue::EType::Device;
			if (!Declared.Name.IsEmpty()) Spec.TypeName = FName(*Declared.Name);
		}
		else
		{
			FSwagValue Default;
			if (V.Init)
			{
				if (!ConstantValue(*V.Init, Default) || Default.Type == FSwagValue::EType::Null)
				{
					Error(V.Init->Span, TEXT("An arg's default must be a plain value, like 0, 2.5, \"red\", true or a color"));
					return;
				}
			}
			else
			{
				Default = DefaultValue(V.Type); // arg int count: 0
				if (Default.IsNull() && V.Type.Name.Equals(TEXT("string"), ESearchCase::IgnoreCase) && V.Type.ArrayDims == 0) Default = FSwagValue::MakeString(FString());
			}
			const FSwagValue::EType Wanted = V.Type.IsUntyped() ? Default.Type : ArgType(V.Type);
			if (Wanted == FSwagValue::EType::Null || (V.Type.IsUntyped() && ArgType(Default) == FSwagValue::EType::Null))
			{
				Error(V.Span, FString::Printf(TEXT("Args can be int, float, string, bool, color or a device type - '%s' isn't one of those"),
					V.Type.IsUntyped() ? Default.TypeName() : *V.Type.ToString()));
				return;
			}
			if (Wanted == FSwagValue::EType::Float && Default.Type == FSwagValue::EType::Int) Default = FSwagValue::MakeFloat(static_cast<double>(Default.I)); // float x = 1
			if (Default.Type != Wanted)
			{
				Error(V.Init ? V.Init->Span : V.Span, FString::Printf(TEXT("'%s' is %s, but its default is %s"), *V.Name, *V.Type.ToString(), *Default.Described()));
				return;
			}
			Spec.Default = Default;
			Spec.Type = Wanted;
		}
		if (P->Args.ContainsByPredicate([&V](const FSwagArgSpec& A) { return A.Name == FName(*V.Name); })) return; // DeclareGlobal already said
		FGlobal& G = Globals.FindChecked(V.Name);
		if (Spec.Type == FSwagValue::EType::Device)
		{
			G.Type = Declared;
			G.Type.bNullable = true;
			G.Type.bExact = false;
		}
		else
		{
			G.Type = TypeOfValue(Spec.Default); // the runner converts what it's given to exactly this type
		}
		G.bTypeSet = true;
		Spec.Global = G.Slot;
		P->Args.Add(MoveTemp(Spec));
	}

	/** The value type an arg's written type stands for; Null if args can't be that type. */
	static FSwagValue::EType ArgType(const FSwagTypeRef& Type)
	{
		if (Type.ArrayDims > 0) return FSwagValue::EType::Null;
		static const TPair<const TCHAR*, FSwagValue::EType> Names[] = {
			{ TEXT("int"), FSwagValue::EType::Int }, { TEXT("float"), FSwagValue::EType::Float }, { TEXT("string"), FSwagValue::EType::String },
			{ TEXT("bool"), FSwagValue::EType::Bool }, { TEXT("color"), FSwagValue::EType::Color },
		};
		for (const auto& N : Names)
		{
			if (Type.Name.Equals(N.Key, ESearchCase::IgnoreCase)) return N.Value;
		}
		return FSwagValue::EType::Null;
	}

	static FSwagValue::EType ArgType(const FSwagValue& Default)
	{
		switch (Default.Type)
		{
		case FSwagValue::EType::Int: case FSwagValue::EType::Float: case FSwagValue::EType::String:
		case FSwagValue::EType::Bool: case FSwagValue::EType::Color:
			return Default.Type;
		default:
			return FSwagValue::EType::Null;
		}
	}

	void DeclareCallable(const FSwagStmt& S)
	{
		const FString& Name = SwagCast<FSwagFnStmt>(S).Name;
		if (const FString* From = Mod().IncludedFunctions.Find(Name))
		{
			Error(S.Span, FString::Printf(TEXT("There's already a function called '%s' (from %s)"), *Name, **From));
			return;
		}
		if (Mod().Functions.Contains(Name) || Swag::FindBuiltin(Name) != INDEX_NONE)
		{
			Error(S.Span, FString::Printf(TEXT("There's already a function called '%s'"), *Name));
			return;
		}
		if (const FString* From = Mod().IncludedStructs.Find(Name))
		{
			Error(S.Span, FString::Printf(TEXT("There's already a struct called '%s' (from %s)"), *Name, **From));
			return;
		}
		if (Mod().Structs.Contains(Name))
		{
			Error(S.Span, FString::Printf(TEXT("There's already a struct called '%s'"), *Name));
			return;
		}

		FSwagFunction F;
		F.Name = FName(*Name);
		{
			const FSwagFnStmt& Fn = SwagCast<FSwagFnStmt>(S);
			F.bExported = Cur == 0 && !Name.StartsWith(TEXT("_")); // the main file's: other scripts may call it on this device
			F.bAsync = Fn.bAsync;
			F.Arity = Fn.Params.Num();
			F.Required = F.Arity;
			for (int32 i = 0; i < Fn.Params.Num(); ++i)
			{
				const FSwagParam& Param = Fn.Params[i];
				if (!Param.Default)
				{
					if (F.Required < F.Arity) Error(Param.Span, TEXT("Parameters with default values must come last"));
					continue;
				}
				if (F.Required == F.Arity) F.Required = i;
				FSwagValue Value;
				if (!ConstantValue(*Param.Default, Value)) Error(Param.Span, TEXT("A default value must be a plain value, like 3, \"hi\", true or null"));
				F.Defaults.Add(Value);
			}
		}
		Mod().Functions.Add(Name, P->Functions.Add(MoveTemp(F)));
		Callables.Add(&S);
		CallableModule.Add(Cur);
	}

	void BeginFrame(EFrame Kind, const FSwagFnStmt* Fn)
	{
		Locals.Reset();
		Top = 0;
		MaxTop = 0;
		Loops.Reset(); // break can't reach out of a function into a loop around its call
		ScopeDepth = 1;
		Frame = Kind;
		CurrentFn = Fn;
	}

	void EndFrame()
	{
		for (const FLocal& L : Locals)
		{
			if (L.bWarnUnused && !L.bRead) Warn(L.Span, UnusedMessage(L.Name));
		}
		Locals.Reset();
		Frame = EFrame::Main;
		CurrentFn = nullptr;
		ScopeDepth = 0;
		Top = 0;
	}

	void Handler(const FSwagWhenStmt& W)
	{
		if (W.Device.IsEmpty())
		{
			if (!W.Params.IsEmpty()) Error(W.DeviceSpan, FString::Printf(TEXT("'%s' has no values to take - write: when %s"), *W.Event, *W.Event));
			SystemHandler(W);
			return;
		}
		FSwagHandler H;
		H.Device = FName(*W.Device);
		H.Event = FName(*W.Event);

		// What the device announces, when the compiler can know: me (this script's own events and its type's),
		// a variable with a device type (arg Door door), or a named device whose type the game gives.
		TArray<FSwagEventInfo> Known;
		bool bKnown = false;
		if (H.Device == SwagEvents::MeDevice)
		{
			for (const TPair<FString, const FSwagEventStmt*>& E : Events) Known.Add(EventInfoOf(*E.Value));
			const FName Self = Schema.SelfType();
			if (const FSwagTypeInfo* Info = Self.IsNone() ? nullptr : TypeInfoOf(Self.ToString()))
			{
				Known.Append(Info->Events);
				bKnown = true;
			}
		}
		else if (FGlobal* G = InLibrary() ? nullptr : Globals.Find(W.Device))
		{
			H.Global = G->Slot; // the variable's value when the event comes, so it can change
			G->bRead = true;
			if (G->bTypeSet && !G->Type.IsDynamic() && !G->Type.Is(FType::EKind::Device) && !G->Type.Is(FType::EKind::Null))
			{
				Error(W.DeviceSpan, FString::Printf(TEXT("'%s' is %s, not a device, so it has no events"), *W.Device, *G->Type.Described()));
			}
			else if (const FSwagTypeInfo* Info = G->bTypeSet && G->Type.Is(FType::EKind::Device) && !G->Type.Name.IsEmpty() ? TypeInfoOf(G->Type.Name) : nullptr)
			{
				Known = Info->Events;
				bKnown = true;
			}
		}
		else if (IsDeviceName(W.Device))
		{
			const FName Type = Schema.DeviceType(H.Device);
			if (const FSwagTypeInfo* Info = Type.IsNone() ? nullptr : TypeInfoOf(Type.ToString()))
			{
				Known = Info->Events;
				bKnown = true;
			}
		}
		else
		{
			TArray<FName> Devices;
			Schema.DeviceNames(Devices);
			TArray<FString> Candidates = ToStrings(Devices);
			for (const TPair<FString, FGlobal>& Global : Globals) Candidates.Add(Global.Key);
			Error(W.DeviceSpan, FString::Printf(TEXT("There's no device or variable called '%s'%s%s"), *W.Device, *DidYouMean(W.Device, Candidates), *ReachHint(W.Device)));
		}

		const FSwagEventInfo* Event = Known.FindByPredicate([&H](const FSwagEventInfo& E) { return E.Name == H.Event; });
		if (bKnown && !Event)
		{
			TArray<FString> Names;
			for (const FSwagEventInfo& E : Known) Names.Add(E.Name.ToString());
			Error(W.DeviceSpan, Names.IsEmpty()
				? FString::Printf(TEXT("'%s' doesn't announce any events"), *W.Device)
				: FString::Printf(TEXT("'%s' has no event called '%s'%s (its events: %s)"), *W.Device, *W.Event, *DidYouMean(W.Event, Names), *FString::Join(Names, TEXT(", "))));
		}
		if (Event && W.Params.Num() > Event->Params.Num())
		{
			Error(W.DeviceSpan, FString::Printf(TEXT("%s.%s gives %d value%s, but this takes %d"), *W.Device, *W.Event,
				Event->Params.Num(), Event->Params.Num() == 1 ? TEXT("") : TEXT("s"), W.Params.Num()));
		}

		const int32 Index = P->Handlers.Add(MoveTemp(H));
		P->Handlers[Index].Entry = P->Code.Num();
		P->Regions.Add({ P->Code.Num(), FString::Printf(TEXT("when %s.%s"), *W.Device, *W.Event) });
		BeginFrame(EFrame::Handler, nullptr);
		for (int32 i = 0; i < W.Params.Num(); ++i) // the event's values are the handler's first registers
		{
			const FSwagParam& Param = W.Params[i];
			if (Param.Default) Error(Param.Span, TEXT("A handler's values can't have defaults - they come from the event"));
			if (FindLocal(Param.Name) != INDEX_NONE) Error(Param.Span, FString::Printf(TEXT("This handler has two values called '%s'"), *Param.Name));
			CheckKnownType(Param.Type, Param.Span);
			const FType Given = Event && Event->Params.IsValidIndex(i) ? InfoType(Event->Params[i].TypeName) : FType::Dyn();
			FType Type = Given;
			FName Filter;
			if (!Param.Type.IsUntyped())
			{
				Type = DeclaredType(Param.Type);
				Type.bExact = false; // checked by the filter (devices) or by the compiler against the event, not at runtime
				if (Type.Is(FType::EKind::Device) && !Type.Name.IsEmpty()) Filter = FName(*Type.Name); // only runs for these
				else CheckFits(Type, Given, Param.Span, Quoted(Param.Name));
			}
			P->Handlers[Index].Filters.Add(Filter);
			FLocal& L = Locals.AddDefaulted_GetRef();
			L.Name = Param.Name;
			L.Depth = 1;
			L.Span = Param.Span;
			L.bWarnUnused = false; // taking a value just to filter on its type is fine
			L.Type = Type;
			Alloc();
		}
		P->Handlers[Index].Arity = W.Params.Num();
		for (const FSwagStmtPtr& S : W.Body->Body) Stmt(*S);
		P->Handlers[Index].FrameSize = FMath::Max(1, MaxTop);
		EndFrame();
		Emit(W.Span, ESwagOp::Halt);
	}

	static FSwagEventInfo EventInfoOf(const FSwagEventStmt& E)
	{
		FSwagEventInfo Info;
		Info.Name = FName(*E.Name);
		for (const FSwagParam& Param : E.Params) Info.Params.Add(ParamInfo(Param));
		return Info;
	}

	/** emit opened(who): one of this script's own events, with a value for each of its parameters. */
	void EmitStmt(const FSwagEmitStmt& E)
	{
		if (InLibrary()) { Error(E.Span, TEXT("Libraries can't emit events - emit from the script that declares them")); return; }
		const FSwagEventStmt* const* Decl = Events.Find(E.Event);
		if (!Decl)
		{
			TArray<FString> Names;
			Events.GenerateKeyArray(Names);
			Error(E.EventSpan, FString::Printf(TEXT("'%s' isn't one of this script's events%s - declare it at the top, like: event %s()"),
				*E.Event, *DidYouMean(E.Event, Names), *E.Event));
			return;
		}
		const TArray<FSwagParam>& Params = (*Decl)->Params;
		if (E.Args.Num() != Params.Num()) Error(E.Span, ArityMessage(TEXT("emit ") + E.Event, Params.Num(), Params.Num(), E.Args.Num()));
		const int32 Mark = Top;
		const int32 Base = Top;
		for (int32 i = 0; i < E.Args.Num(); ++i)
		{
			const int32 Reg = Alloc();
			const FType Type = Expr(*E.Args[i], Reg);
			if (Params.IsValidIndex(i) && !Params[i].Type.IsUntyped())
			{
				const FType Wanted = DeclaredType(Params[i].Type);
				const FString What = FString::Printf(TEXT("%s's '%s'"), *E.Event, *Params[i].Name);
				CheckFits(Wanted, Type, E.Args[i]->Span, What);
				Coerce(Wanted, Type, Reg, E.Args[i]->Span, What);
			}
		}
		Emit(E.Span, ESwagOp::EmitEvent, AddName((*Decl)->Name), Base, E.Args.Num());
		FreeTo(Mark);
	}

	// ---- device types --------------------------------------------------------------------------

	/** What a device type offers, when the game describes it (ISwagSchema::DescribeType); null if it doesn't. Asked once per name. */
	const FSwagTypeInfo* TypeInfoOf(const FString& Type)
	{
		// Shared pointers: a caller may hold one answer while compiling more code adds others to the map
		if (const TSharedPtr<FSwagTypeInfo>* Cached = TypeInfos.Find(Type)) return Cached->IsValid() ? &**Cached : nullptr;
		TSharedRef<FSwagTypeInfo> Info = MakeShared<FSwagTypeInfo>();
		const bool bKnown = Schema.DescribeType(FName(*Type), *Info);
		TypeInfos.Add(Type, bKnown ? TSharedPtr<FSwagTypeInfo>(Info) : TSharedPtr<FSwagTypeInfo>());
		return bKnown ? &*Info : nullptr;
	}

	/** In a game of typed devices, things in the world aren't names in the code: how to reach one instead. */
	FString ReachHint(const FString& Name) const
	{
		if (!Schema.HasClosedTypes()) return FString();
		return FString::Printf(TEXT(" (to use something in the world, take it as an arg - arg Entity %s - and pick it in the editor, or look it up: find(\"%s\"))"), *Name, *Name);
	}

	/** Games that describe every type: an unknown type name is a typo. */
	void CheckKnownType(const FSwagTypeRef& Ref, const FSwagSpan& Span)
	{
		if (Ref.IsUntyped() || !Schema.HasClosedTypes()) return;
		const FType T = TypeFromRef(Ref);
		if (T.Kind != FType::EKind::Device || T.Name.IsEmpty() || TypeInfoOf(T.Name)) return;
		Error(Span, FString::Printf(TEXT("There's no type called '%s' - a script is a type named after its file (door.swag is Door)"), *T.Name));
	}

	/** A type as a description writes it ("int", "true/false", "text", "Entity", "Door[]", "any", "" for nothing) as a static type. */
	FType InfoType(const FString& Name) const
	{
		using EKind = FType::EKind;
		if (Name.IsEmpty()) return FType::Of(EKind::Null); // returns nothing
		FString Base = Name;
		int32 Dims = 0;
		while (Base.EndsWith(TEXT("[]"))) { Base = Base.Left(Base.Len() - 2); ++Dims; }
		FType T;
		if (Base == TEXT("any") || Base == TEXT("any value") || Base == TEXT("value") || Base == TEXT("unsupported value")) T = FType::Dyn(); // SwagBindings::FriendlyType's words too
		else if (Base == TEXT("true/false")) T = FType::Of(EKind::Bool, false);
		else if (Base == TEXT("text")) T = FType::Of(EKind::String, false);
		else
		{
			FSwagTypeRef Ref;
			Ref.Name = Base;
			T = TypeFromRef(Ref);
			T.bExact = false; // from outside: the compiler can't vouch for it
		}
		T.Dims = Dims;
		if (Dims > 0 || !T.IsPrimitive()) T.bNullable = !T.IsDynamic();
		return T;
	}

	/** A variable's static type without reading it (for checking a call on it). Null if it isn't a variable or its type is unknown. */
	const FType* VariableType(const FString& Name) const
	{
		if (const int32 Slot = FindLocal(Name); Slot != INDEX_NONE) return &Locals[Slot].Type;
		const FGlobal* G = InLibrary() ? nullptr : Globals.Find(Name);
		return G && G->bTypeSet ? &G->Type : nullptr;
	}

	/** when tick / on begin */
	void SystemHandler(const FSwagWhenStmt& W)
	{
		const FName Event(*W.Event);
		if (Event != SwagEvents::Begin && Event != SwagEvents::Tick)
		{
			Error(W.DeviceSpan, FString::Printf(TEXT("'%s' isn't an event%s (built-in events: begin, tick; device events look like lamp.toggled)"),
				*W.Event, *DidYouMean(W.Event, { TEXT("begin"), TEXT("tick") })));
		}
		const int32 Index = P->Handlers.Add({ NAME_None, Event == SwagEvents::Begin ? SwagEvents::Begin : SwagEvents::Tick, P->Code.Num() });
		P->Regions.Add({ P->Code.Num(), FString::Printf(TEXT("when %s"), *W.Event.ToLower()) });
		BeginFrame(EFrame::Handler, nullptr);
		for (const FSwagStmtPtr& S : W.Body->Body) Stmt(*S);
		P->Handlers[Index].FrameSize = FMath::Max(1, MaxTop);
		EndFrame();
		Emit(W.Span, ESwagOp::Halt);
	}

	void Callable(int32 Index)
	{
		const FSwagStmt& S = *Callables[Index];
		P->Functions[Index].Entry = P->Code.Num();

		{
			const FSwagFnStmt& Fn = SwagCast<FSwagFnStmt>(S);
			P->Regions.Add({ P->Code.Num(), InLibrary() ? FString::Printf(TEXT("%s() in %s"), *Fn.Name, *Mod().Path) : Fn.Name + TEXT("()") });
			const FSig Signature = Sig(Index); // the callers made sure each typed argument is exactly its type
			BeginFrame(EFrame::Function, &Fn);
			for (int32 i = 0; i < Fn.Params.Num(); ++i)
			{
				const FSwagParam& Param = Fn.Params[i];
				if (FindLocal(Param.Name) != INDEX_NONE)
				{
					Error(Param.Span, FString::Printf(TEXT("%s() has two parameters called '%s'"), *Fn.Name, *Param.Name));
				}
				FLocal& L = Locals.AddDefaulted_GetRef(); // the caller put the args in registers 0..N-1
				L.Name = Param.Name;
				L.Depth = 1;
				L.Span = Param.Span;
				L.bWarnUnused = false;
				L.Type = Signature.Params[i];
				Alloc();
			}
			for (const FSwagStmtPtr& Child : Fn.Body->Body) Stmt(*Child);
			if (!Fn.ReturnType.IsUntyped() && !Fn.ReturnType.IsVoid() && !AlwaysReturns(*Fn.Body))
			{
				Error(Fn.Span, FString::Printf(TEXT("%s() says it returns %s, but can reach its end without a return"), *Fn.Name, *Fn.ReturnType.ToString()));
			}
			P->Functions[Index].FrameSize = FMath::Max(1, MaxTop);
			EndFrame();
		}
		Emit(S.Span, ESwagOp::Return, KValue(FSwagValue())); // falling off the end returns null
	}

	// ---- statements --------------------------------------------------------

	void Stmt(const FSwagStmt& S)
	{
		switch (S.Kind)
		{
		case ESwagStmt::Expr:
		{
			const int32 Mark = Top;
			Expr(*SwagCast<FSwagExprStmt>(S).Expr, Alloc()); // the value is thrown away
			FreeTo(Mark);
			break;
		}
		case ESwagStmt::Var:     VarStmt(SwagCast<FSwagVarStmt>(S)); break;
		case ESwagStmt::Emit:    EmitStmt(SwagCast<FSwagEmitStmt>(S)); break;
		case ESwagStmt::Assign:  AssignStmt(SwagCast<FSwagAssignStmt>(S)); break;
		case ESwagStmt::If:      IfStmt(SwagCast<FSwagIfStmt>(S)); break;
		case ESwagStmt::Foreach: ForeachStmt(SwagCast<FSwagForeachStmt>(S)); break;
		case ESwagStmt::Return:  ReturnStmt(SwagCast<FSwagReturnStmt>(S)); break;
		case ESwagStmt::Block:
			++ScopeDepth;
			for (const FSwagStmtPtr& Child : SwagCast<FSwagBlockStmt>(S).Body) Stmt(*Child);
			EndScope(S.Span);
			break;
		case ESwagStmt::Repeat:
			RepeatStmt(SwagCast<FSwagRepeatStmt>(S));
			break;
		case ESwagStmt::Break:    BreakOrContinue(S, true); break;
		case ESwagStmt::Continue: BreakOrContinue(S, false); break;
		case ESwagStmt::While:
		{
			const FSwagWhileStmt& W = SwagCast<FSwagWhileStmt>(S);
			const int32 Head = P->Code.Num();
			const int32 Exit = CondJump(*W.Cond, false);
			BeginLoop();
			Stmt(*W.Body);
			const FLoop Loop = EndLoop(Head); // continue: check the condition again
			Emit(S.Span, ESwagOp::Jump, Head);
			Patch(Exit);
			PatchBreaks(Loop);
			// `on begin` waits for the main code to finish, so a top-level `while true` with no break starves it
			const bool bForever = W.Cond->Kind == ESwagExpr::Bool && SwagCast<FSwagBoolExpr>(*W.Cond).Value && Loop.Breaks.IsEmpty();
			if (bForever && Frame == EFrame::Main && ScopeDepth == 0 && BeginLine > 0)
			{
				Warn(S.Span, FString::Printf(TEXT("This loop never ends, so the begin handler on line %d never starts - put it in a when tick, or add a break"), BeginLine));
			}
			break;
		}
		case ESwagStmt::Await:
		{
			const FSwagAwaitStmt& A = SwagCast<FSwagAwaitStmt>(S);
			if (!A.Device) // await tick: pause until the next frame
			{
				if (FName(*A.Event) != SwagEvents::Tick)
				{
					Error(S.Span, FString::Printf(TEXT("You can't await '%s' - try await tick (the next frame) or a device event like await door.opened"), *A.Event));
				}
				Emit(S.Span, ESwagOp::AwaitEvent, AddName(TEXT("tick")), -1);
				break;
			}
			const int32 Mark = Top;
			FType DeviceType;
			const int32 Device = ExprReg(*A.Device, &DeviceType);
			if (!DeviceType.IsDynamic() && !DeviceType.Is(FType::EKind::Device))
			{
				Error(S.Span, FString::Printf(TEXT("await needs a device's event, like await door.opened - but this is %s"), *DeviceType.Described()));
			}
			Emit(S.Span, ESwagOp::AwaitEvent, AddName(A.Event), Device);
			FreeTo(Mark);
			break;
		}
		case ESwagStmt::Fn: case ESwagStmt::When: case ESwagStmt::Enum: case ESwagStmt::Import: case ESwagStmt::Struct: case ESwagStmt::Event:
			Error(S.Span, TEXT("Functions, when handlers, events, enums, structs and imports go at the top level of the file, not inside a block"));
			break;
		}
	}

	/** A block's locals go out of scope: their registers are free again. (No instruction: nothing needs clearing.) */
	void EndScope(const FSwagSpan& Span)
	{
		--ScopeDepth;
		while (!Locals.IsEmpty() && Locals.Last().Depth > ScopeDepth)
		{
			const FLocal& L = Locals.Last();
			if (L.bWarnUnused && !L.bRead) Warn(L.Span, UnusedMessage(L.Name));
			Locals.Pop();
		}
		FreeTo(Locals.Num());
	}

	/** The newest register (just filled with the value) becomes the local - no store needed. */
	int32 DeclareLocal(const FString& Name, const FSwagSpan& Span, bool bWarnShadowing, const FType& Type)
	{
		for (int32 i = Locals.Num() - 1; i >= 0 && Locals[i].Depth == ScopeDepth; --i)
		{
			if (Locals[i].Name == Name)
			{
				Error(Span, FString::Printf(TEXT("'%s' already exists in this block"), *Name));
				bWarnShadowing = false;
				break;
			}
		}
		if (bWarnShadowing && IsVariable(Name))
		{
			Warn(Span, FString::Printf(TEXT("'%s' hides another variable with the same name - rename one to avoid mix-ups"), *Name));
		}
		WarnIfColor(Name, Span);
		check(Top == Locals.Num() + 1); // the value is in register Locals.Num(), with nothing above it
		FLocal& L = Locals.AddDefaulted_GetRef();
		L.Name = Name;
		L.Depth = ScopeDepth;
		L.Span = Span;
		L.Type = Type;
		return Locals.Num() - 1;
	}

	FSwagValue DefaultValue(const FSwagTypeRef& Type) const
	{
		FSwagValue Value; // null
		if (Type.ArrayDims == 0)
		{
			if (Type.Name.Equals(TEXT("int"), ESearchCase::IgnoreCase)) Value = FSwagValue::MakeInt(0);
			else if (Type.Name.Equals(TEXT("float"), ESearchCase::IgnoreCase)) Value = FSwagValue::MakeFloat(0.0);
			else if (Type.Name.Equals(TEXT("bool"), ESearchCase::IgnoreCase)) Value = FSwagValue::MakeBool(false);
			else if (Type.Name.Equals(TEXT("color"), ESearchCase::IgnoreCase)) Value = FSwagValue::MakeColor(0, 0, 0);
		}
		return Value;
	}

	void VarStmt(const FSwagVarStmt& V)
	{
		if (V.bArg)
		{
			// No code: the runner put the value in the global before the program started (DeclareArg)
			if (Frame != EFrame::Main || ScopeDepth != 0)
			{
				Error(V.Span, TEXT("Args go at the top level of a program - not inside functions, handlers or blocks"));
			}
			return;
		}
		if (IsDeviceName(V.Name) && !IsVariable(V.Name)) Error(V.Span, FString::Printf(TEXT("'%s' is already the name of a device"), *V.Name));
		CheckKnownType(V.Type, V.Span);

		const FString What = Quoted(V.Name);
		if (ScopeDepth == 0)
		{
			const int32 Mark = Top;
			FType ValueType;
			int32 Value;
			if (V.Init) Value = ExprRK(*V.Init, &ValueType);
			else
			{
				const FSwagValue Default = DefaultValue(V.Type);
				ValueType = TypeOfValue(Default);
				Value = KValue(Default);
			}
			FGlobal& G = Globals.FindChecked(V.Name);
			if (V.Type.IsUntyped()) AssignType(G.Type, G.bTypeSet, ValueType, V.Span, What);
			else
			{
				G.Type = DeclaredType(V.Type);
				G.bTypeSet = true;
				CheckFits(G.Type, ValueType, V.Span, What);
			}
			if (NeedsCoerce(G.Type, ValueType)) Coerce(G.Type, ValueType, Value = AsReg(Value, V.Span), V.Span, V.Name);
			Emit(V.Span, ESwagOp::SetGlobal, G.Slot, Value);
			FreeTo(Mark);
			return;
		}
		const int32 Reg = Alloc();
		FType ValueType;
		if (V.Init) ValueType = Expr(*V.Init, Reg);
		else
		{
			const FSwagValue Default = DefaultValue(V.Type);
			ValueType = TypeOfValue(Default);
			Emit(V.Span, ESwagOp::LoadK, Reg, AddConst(Default));
		}
		FType Type;
		bool bSet = false;
		if (V.Type.IsUntyped()) AssignType(Type, bSet, ValueType, V.Span, What);
		else
		{
			Type = DeclaredType(V.Type);
			CheckFits(Type, ValueType, V.Span, What);
		}
		Coerce(Type, ValueType, Reg, V.Span, V.Name);
		DeclareLocal(V.Name, V.Span, true, Type);
	}

	/**
	 * Device properties are getters and setters: `lamp.level` reads level() or GetLevel(),
	 * `lamp.level = 3` calls SetLevel(3). Checked here for devices named in code; at run time otherwise.
	 */
	void PropertyAssign(const FSwagAssignStmt& A)
	{
		const FSwagMethodExpr& Prop = SwagCast<FSwagMethodExpr>(*A.Target);
		const FString Setter = TEXT("Set") + Prop.Method;
		const FString Nice = Prop.Method.Left(1).ToUpper() + Prop.Method.RightChop(1); // for messages: color -> Color
		FString Getter = Prop.Method;

		if (Prop.Target->Kind == ESwagExpr::Name)
		{
			const FString& TargetName = SwagCast<FSwagNameExpr>(*Prop.Target).Name;
			if (!IsVariable(TargetName) && IsDeviceName(TargetName))
			{
				const FName Device(*TargetName);
				if (Schema.MethodArity(Device, FName(*Setter)) != 1)
				{
					Error(A.Span, FString::Printf(TEXT("'%s' has no property '%s' you can set - that needs a function Set%s(value) on the device"),
						*TargetName, *Prop.Method, *Nice));
					return;
				}
				if (A.Op != ESwagAssignOp::Set && !ResolveGetter(Device, Prop.Method, Getter))
				{
					Error(A.Span, FString::Printf(TEXT("'%s' has no property '%s' you can read - that needs a function Get%s() on the device"),
						*TargetName, *Prop.Method, *Nice));
					return;
				}
			}
		}

		const int32 Mark = Top;
		FType TargetType;
		const int32 Target = ExprReg(*Prop.Target, &TargetType);
		const FType Field = MemberType(TargetType, Prop.Method, A.Span); // a struct's field type; Dynamic for devices
		int32 Value;
		FType ValueType;
		if (A.Op != ESwagAssignOp::Set)
		{
			Value = Alloc();
			Emit(A.Span, ESwagOp::Move, Value, Target);
			Emit(A.Span, ESwagOp::CallMethod, Value, AddName(Getter), 0); // a struct field, or the device's getter
			FType Operand;
			const int32 Right = ExprRK(*A.Value, &Operand);
			ValueType = BinaryType(ToBinary(A.Op), Field, Operand, A.Span);
			Emit(A.Span, ToOp(A.Op), Value, Value, Right);
		}
		else
		{
			Value = ExprRK(*A.Value, &ValueType);
		}
		CheckFits(Field, ValueType, A.Span, FString::Printf(TEXT("'%s'"), *Prop.Method));
		Emit(A.Span, ESwagOp::SetMember, Target, AddName(Prop.Method), Value); // a struct field, or the device's Set<Name>
		FreeTo(Mark);
	}

	/** level() if the device has it, else GetLevel(). */
	bool ResolveGetter(FName Device, const FString& Property, FString& OutMethod) const
	{
		if (Schema.MethodArity(Device, FName(*Property)) == 0) { OutMethod = Property; return true; }
		if (Schema.MethodArity(Device, FName(*(TEXT("Get") + Property))) == 0) { OutMethod = TEXT("Get") + Property; return true; }
		return false;
	}

	/** RK(Operand) as a register (ExpectArray needs one): a constant is loaded into a new temporary. */
	int32 AsReg(int32 Operand, const FSwagSpan& Span)
	{
		if (Operand >= 0) return Operand;
		const int32 Reg = Alloc();
		Emit(Span, ESwagOp::LoadK, Reg, -1 - Operand);
		return Reg;
	}

	void AssignStmt(const FSwagAssignStmt& A)
	{
		if (A.Target->Kind == ESwagExpr::Method)
		{
			PropertyAssign(A);
			return;
		}
		if (A.Target->Kind == ESwagExpr::Index)
		{
			const FSwagIndexExpr& I = SwagCast<FSwagIndexExpr>(*A.Target);
			const int32 Mark = Top;
			FType ArrayType, IndexType;
			const int32 Array = ExprReg(*I.Target, &ArrayType);
			const int32 Index = ExprRK(*I.Index, &IndexType);
			const FType Item = ItemType(ArrayType, IndexType, A.Span);
			int32 Value;
			FType ValueType;
			if (A.Op != ESwagAssignOp::Set)
			{
				Value = Alloc();
				Emit(A.Span, ESwagOp::Index, Value, Array, Index);
				FType Operand;
				const int32 Right = ExprRK(*A.Value, &Operand);
				ValueType = BinaryType(ToBinary(A.Op), Item, Operand, A.Span);
				Emit(A.Span, ToOp(A.Op), Value, Value, Right);
			}
			else
			{
				Value = ExprRK(*A.Value, &ValueType);
				if (A.bExpectArray) Emit(A.Span, ESwagOp::ExpectArray, Value = AsReg(Value, A.Span));
			}
			CheckFits(Item, ValueType, A.Span, ArrayType.IsMap() ? TEXT("Each value of this map") : TEXT("Each item of this array"));
			Emit(A.Span, ESwagOp::SetIndex, Array, Index, Value);
			FreeTo(Mark);
			return;
		}

		const FString& Name = SwagCast<FSwagNameExpr>(*A.Target).Name;
		const int32 Slot = FindLocal(Name);
		FGlobal* G = Slot == INDEX_NONE ? FindGlobal(Name, A.Span, A.Op != ESwagAssignOp::Set) : nullptr;

		if (A.Op != ESwagAssignOp::Set)
		{
			if (Slot == INDEX_NONE && !G)
			{
				Error(A.Span, FString::Printf(TEXT("'%s' doesn't exist yet - give it a value first, like: %s is 0"), *Name, *Name));
				return;
			}
			if (Slot != INDEX_NONE) Locals[Slot].bRead = true;
			const FType VarType = Slot != INDEX_NONE ? Locals[Slot].Type : (G->bTypeSet ? G->Type : FType::Dyn());
			const FString What = Quoted(Name);

			// x++ / x += 3 / x -= 1 with a whole-number literal: one instruction
			if ((A.Op == ESwagAssignOp::Add || A.Op == ESwagAssignOp::Sub) && A.Value->Kind == ESwagExpr::Int)
			{
				const int64 Amount = SwagCast<FSwagIntExpr>(*A.Value).Value;
				if (Amount >= 0 && Amount <= 0x7fffffff)
				{
					CheckFits(VarType, BinaryType(ToBinary(A.Op), VarType, FType::Of(FType::EKind::Int), A.Span), A.Span, What);
					const int32 Delta = static_cast<int32>(A.Op == ESwagAssignOp::Add ? Amount : -Amount);
					if (Slot != INDEX_NONE) Emit(A.Span, ESwagOp::AddInt, Slot, Delta);
					else Emit(A.Span, ESwagOp::AddGlobalInt, G->Slot, Delta);
					return;
				}
			}

			const int32 Mark = Top;
			FType Operand;
			const int32 Right = ExprRK(*A.Value, &Operand);
			const FType Result = BinaryType(ToBinary(A.Op), VarType, Operand, A.Span);
			CheckFits(VarType, Result, A.Span, What);
			const ESwagOp Op = ArithOp(ToBinary(A.Op), VarType, Operand);
			if (Slot != INDEX_NONE)
			{
				Emit(A.Span, Op, Slot, Slot, Right); // x += y: one instruction, straight into x
				Coerce(VarType, Result, Slot, A.Span, Name);
			}
			else
			{
				const int32 Temp = Alloc();
				Emit(A.Span, ESwagOp::GetGlobal, Temp, G->Slot);
				Emit(A.Span, Op, Temp, Temp, Right);
				Coerce(VarType, Result, Temp, A.Span, Name);
				Emit(A.Span, ESwagOp::SetGlobal, G->Slot, Temp);
			}
			FreeTo(Mark);
			return;
		}

		if (Slot == INDEX_NONE && !G && IsDeviceName(Name))
		{
			Error(A.Span, FString::Printf(TEXT("'%s' is a device - you can call its functions, but not replace it"), *Name));
			return;
		}
		const FString What = Quoted(Name);
		if (Slot != INDEX_NONE)
		{
			// Straight into the local's register - unless the value is worked out in steps that write the
			// destination before reading everything (x = y and x), where x has to stay intact until the end.
			const bool bInSteps = A.Value->Kind == ESwagExpr::Logical || A.Value->Kind == ESwagExpr::Coalesce;
			FType ValueType;
			if (bInSteps)
			{
				const int32 Temp = Alloc();
				ValueType = Expr(*A.Value, Temp);
				Emit(A.Span, ESwagOp::Move, Slot, Temp);
				FreeTo(Temp);
			}
			else
			{
				ValueType = Expr(*A.Value, Slot);
			}
			if (A.bExpectArray) Emit(A.Span, ESwagOp::ExpectArray, Slot);
			bool bSet = true;
			AssignType(Locals[Slot].Type, bSet, ValueType, A.Span, What);
			Coerce(Locals[Slot].Type, ValueType, Slot, A.Span, Name);
			return;
		}
		if (G)
		{
			const int32 Mark = Top;
			FType ValueType;
			int32 Value = ExprRK(*A.Value, &ValueType);
			if (A.bExpectArray) Emit(A.Span, ESwagOp::ExpectArray, Value = AsReg(Value, A.Span));
			AssignType(G->Type, G->bTypeSet, ValueType, A.Span, What);
			if (NeedsCoerce(G->Type, ValueType)) Coerce(G->Type, ValueType, Value = AsReg(Value, A.Span), A.Span, Name);
			Emit(A.Span, ESwagOp::SetGlobal, G->Slot, Value);
			FreeTo(Mark);
			return;
		}
		const int32 Reg = Alloc(); // first use inside a block or function
		const FType ValueType = Expr(*A.Value, Reg);
		if (A.bExpectArray) Emit(A.Span, ESwagOp::ExpectArray, Reg);
		FType Type;
		bool bSet = false;
		AssignType(Type, bSet, ValueType, A.Span, What);
		Coerce(Type, ValueType, Reg, A.Span, Name);
		DeclareLocal(Name, A.Span, false, Type);
	}

	void IfStmt(const FSwagIfStmt& IfS)
	{
		if (IfS.bBind)
		{
			// if Lamp l = find("desk lamp"): the value's register becomes l in the then-branch.
			const int32 Reg = Alloc();
			const FType ValueType = Expr(*IfS.Cond, Reg);
			const int32 ToElse = Emit(IfS.Span, ESwagOp::JumpIfNull, 0, Reg);
			FType Bound = IfS.BindType.IsUntyped() ? ValueType : DeclaredType(IfS.BindType);
			if (!IfS.BindType.IsUntyped()) CheckFits(Bound, ValueType, IfS.Span, Quoted(IfS.BindName));
			Bound.bNullable = false; // that's what the test is for
			Bound.bExact = false;
			++ScopeDepth;
			DeclareLocal(IfS.BindName, IfS.Span, true, Bound);
			Stmt(*IfS.Then);
			EndScope(IfS.Span); // frees Reg too
			const int32 ToEnd = IfS.Else ? Emit(IfS.Span, ESwagOp::Jump) : INDEX_NONE;
			Patch(ToElse);
			if (IfS.Else) Stmt(*IfS.Else);
			Patch(ToEnd);
			return;
		}
		const int32 ToElse = CondJump(*IfS.Cond, false);
		Stmt(*IfS.Then);
		if (!IfS.Else)
		{
			Patch(ToElse);
			return;
		}
		const int32 ToEnd = Emit(IfS.Span, ESwagOp::Jump);
		Patch(ToElse);
		Stmt(*IfS.Else);
		Patch(ToEnd);
	}

	/**
	 * Jumps when Cond is bWhen; returns the jump to Patch (INDEX_NONE if it can never jump).
	 * LEARN: a comparison becomes one instruction that compares and jumps (LtJump...), so `while n < 10` costs
	 * one instruction per round, not three. `not x` just flips which way we jump.
	 */
	int32 CondJump(const FSwagExpr& Cond, bool bWhen)
	{
		if (Cond.Kind == ESwagExpr::Bool)
		{
			const bool bValue = SwagCast<FSwagBoolExpr>(Cond).Value;
			return bValue == bWhen ? Emit(Cond.Span, ESwagOp::Jump) : INDEX_NONE; // while true: no test at all
		}
		if (Cond.Kind == ESwagExpr::Unary && SwagCast<FSwagUnaryExpr>(Cond).Op == ESwagUnary::Not)
		{
			const FSwagExpr& Operand = *SwagCast<FSwagUnaryExpr>(Cond).Operand;
			if (Operand.Kind != ESwagExpr::Unary) return CondJump(Operand, !bWhen);
		}
		const int32 Mark = Top;
		int32 Jump;
		if (Cond.Kind == ESwagExpr::Binary && IsComparison(SwagCast<FSwagBinaryExpr>(Cond).Op))
		{
			const FSwagBinaryExpr& B = SwagCast<FSwagBinaryExpr>(Cond);
			FType LeftType, RightType;
			const int32 Left = ExprRK(*B.Left, &LeftType);
			const int32 Right = ExprRK(*B.Right, &RightType);
			BinaryType(B.Op, LeftType, RightType, Cond.Span); // reports comparing things that can't be ordered
			// The fused ops jump when the comparison is false; to jump when it's true, test the opposite one.
			// Two certain ints: the unchecked version.
			const bool bInts = LeftType.ExactInt() && RightType.ExactInt();
			Jump = Emit(Cond.Span, CompareJump(bWhen ? Opposite(B.Op) : B.Op, bInts), 0, Left, Right);
		}
		else
		{
			FType Type;
			const int32 Reg = ExprReg(Cond, &Type);
			RequireBool(Type, Cond.Span);
			Jump = Emit(Cond.Span, ESwagOp::JumpIf, 0, Reg, bWhen ? 1 : 0);
		}
		FreeTo(Mark);
		return Jump;
	}

	static bool IsComparison(ESwagBinary Op)
	{
		return Op == ESwagBinary::Eq || Op == ESwagBinary::Ne || Op == ESwagBinary::Lt
			|| Op == ESwagBinary::Le || Op == ESwagBinary::Gt || Op == ESwagBinary::Ge;
	}

	static ESwagBinary Opposite(ESwagBinary Op)
	{
		switch (Op)
		{
		case ESwagBinary::Eq: return ESwagBinary::Ne;
		case ESwagBinary::Ne: return ESwagBinary::Eq;
		case ESwagBinary::Lt: return ESwagBinary::Ge;
		case ESwagBinary::Le: return ESwagBinary::Gt;
		case ESwagBinary::Gt: return ESwagBinary::Le;
		default:              return ESwagBinary::Lt;
		}
	}

	static ESwagOp CompareJump(ESwagBinary Op, bool bInts)
	{
		int32 Offset;
		switch (Op)
		{
		case ESwagBinary::Eq: Offset = 0; break;
		case ESwagBinary::Ne: Offset = 1; break;
		case ESwagBinary::Lt: Offset = 2; break;
		case ESwagBinary::Le: Offset = 3; break;
		case ESwagBinary::Gt: Offset = 4; break;
		default:              Offset = 5; break;
		}
		return static_cast<ESwagOp>(static_cast<int32>(bInts ? ESwagOp::EqJumpII : ESwagOp::EqJump) + Offset);
	}

	/** repeat until X: checked before each round, so it's `while not X`. */
	void RepeatUntil(const FSwagRepeatStmt& R)
	{
		const int32 Head = P->Code.Num();
		const int32 Exit = CondJump(*R.Until, true);
		BeginLoop();
		Stmt(*R.Body);
		const FLoop Loop = EndLoop(Head);
		Emit(R.Span, ESwagOp::Jump, Head);
		Patch(Exit);
		PatchBreaks(Loop);
	}

	/** repeat N: like foreach, minus the array. Hidden locals hold the count and how many times we've run. */
	void RepeatStmt(const FSwagRepeatStmt& R)
	{
		if (R.Until)
		{
			RepeatUntil(R);
			return;
		}
		++ScopeDepth;
		const int32 CountSlot = Alloc();
		const FType CountType = Expr(*R.Count, CountSlot);
		if (!CountType.IsDynamic() && !CountType.IsNumber())
		{
			Error(R.Span, FString::Printf(TEXT("repeat needs a number of times, like repeat 3 - but this is %s"), *CountType.Described()));
		}
		AddHidden(TEXT("#count"), CountType);
		const int32 DoneSlot = Alloc();
		Emit(R.Span, ESwagOp::LoadK, DoneSlot, AddConst(FSwagValue::MakeInt(0)));
		AddHidden(TEXT("#done"), FType::Of(FType::EKind::Int));

		const int32 Head = P->Code.Num();
		const int32 Exit = Emit(R.Span, CountType.ExactInt() ? ESwagOp::LtJumpII : ESwagOp::LtJump, 0, DoneSlot, CountSlot); // #done < #count ?

		BeginLoop();
		Stmt(*R.Body);
		const FLoop Loop = EndLoop(P->Code.Num());    // continue: count this round and go on

		Emit(R.Span, ESwagOp::AddInt, DoneSlot, 1);
		Emit(R.Span, ESwagOp::Jump, Head);
		Patch(Exit);
		PatchBreaks(Loop);
		EndScope(R.Span);
	}

	void ForeachStmt(const FSwagForeachStmt& F)
	{
		// Hidden locals hold the array and the position; the loop variable is fresh each iteration.
		++ScopeDepth;
		const int32 ItemsSlot = Alloc();
		const FType ItemsType = Expr(*F.Items, ItemsSlot);
		if (!ItemsType.IsDynamic() && !ItemsType.IsArray() && !ItemsType.IsMap())
		{
			Error(F.Span, FString::Printf(TEXT("foreach needs an array or a map, but this is %s"), *ItemsType.Described()));
		}
		AddHidden(TEXT("#items"), ItemsType);
		const int32 IndexSlot = Alloc();
		Emit(F.Span, ESwagOp::LoadK, IndexSlot, AddConst(FSwagValue::MakeInt(0)));
		AddHidden(TEXT("#i"), FType::Of(FType::EKind::Int));

		const int32 Head = P->Code.Num();
		const int32 Length = Alloc();
		Emit(F.Span, ESwagOp::Len, Length, ItemsSlot);
		const int32 Exit = Emit(F.Span, ESwagOp::LtJumpII, 0, IndexSlot, Length); // both certain ints (Len makes one)
		FreeTo(Length);

		BeginLoop();
		++ScopeDepth;
		const int32 Var = Alloc();
		// What each name gets: an array's items (or index, item); a map's keys (or key, value).
		const FType First = ItemsType.IsMap() ? *ItemsType.Key : F.ValueVar.IsEmpty() ? (ItemsType.IsArray() ? ItemsType.Element() : FType::Dyn())
			: ItemsType.IsArray() ? FType::Of(FType::EKind::Int) : FType::Dyn();
		const ESwagOp Op = !F.ValueVar.IsEmpty() ? ESwagOp::ForPair : ItemsType.IsArray() ? ESwagOp::Index : ESwagOp::ForItem;
		Emit(F.Span, Op, Var, ItemsSlot, IndexSlot);
		Locals[DeclareLocal(F.Var, F.Span, true, First)].bWarnUnused = false;
		if (!F.ValueVar.IsEmpty())
		{
			const int32 ValueReg = Alloc();
			check(ValueReg == Var + 1); // ForPair writes the value right after the key
			(void)ValueReg;
			const FType Second = ItemsType.IsMap() ? *ItemsType.Value : ItemsType.IsArray() ? ItemsType.Element() : FType::Dyn();
			Locals[DeclareLocal(F.ValueVar, F.Span, true, Second)].bWarnUnused = false;
		}
		for (const FSwagStmtPtr& Child : F.Body->Body) Stmt(*Child);
		EndScope(F.Span);
		const FLoop Loop = EndLoop(P->Code.Num()); // continue: move to the next item

		Emit(F.Span, ESwagOp::AddInt, IndexSlot, 1);
		Emit(F.Span, ESwagOp::Jump, Head);
		Patch(Exit);
		PatchBreaks(Loop);
		EndScope(F.Span);
	}

	// ---- loops: every loop calls BeginLoop just before its body and EndLoop just after ----

	void BeginLoop() { Loops.Add({ Locals.Num() }); }

	/** Points this loop's `continue`s at ContinueTarget (where its next round starts). Breaks are patched with PatchBreaks. */
	FLoop EndLoop(int32 ContinueTarget)
	{
		FLoop Loop = Loops.Pop();
		for (const int32 Jump : Loop.Continues) P->Code[Jump].A = ContinueTarget;
		return Loop;
	}

	/** Call where the loop exits: every `break` jumps here. */
	void PatchBreaks(const FLoop& Loop)
	{
		for (const int32 Jump : Loop.Breaks) Patch(Jump);
	}

	void BreakOrContinue(const FSwagStmt& S, bool bBreak)
	{
		if (Loops.IsEmpty())
		{
			Error(S.Span, FString::Printf(TEXT("%s only works inside a loop (while, foreach or repeat)"), bBreak ? TEXT("break") : TEXT("continue")));
			return;
		}
		// Locals made inside the body just stop being used: registers need no popping.
		FLoop& Loop = Loops.Last();
		(bBreak ? Loop.Breaks : Loop.Continues).Add(Emit(S.Span, ESwagOp::Jump));
	}

	/** The newest register becomes a compiler-made local (#count, #i): players can't name it. */
	int32 AddHidden(const TCHAR* Name, const FType& Type)
	{
		check(Top == Locals.Num() + 1);
		FLocal& L = Locals.AddDefaulted_GetRef();
		L.Name = Name;
		L.Depth = ScopeDepth;
		L.bRead = true;
		L.bWarnUnused = false;
		L.Type = Type;
		return Locals.Num() - 1;
	}

	void ReturnStmt(const FSwagReturnStmt& R)
	{
		if (Frame == EFrame::Main)
		{
			Error(R.Span, TEXT("return only works inside a function or when handler"));
			return;
		}
		const bool bTyped = CurrentFn && !CurrentFn->ReturnType.IsUntyped();
		const bool bVoid = !CurrentFn || CurrentFn->ReturnType.IsVoid();
		const int32 Mark = Top;
		int32 Value;
		if (R.Value)
		{
			if (bVoid) Error(R.Span, TEXT("A when handler or a void function can't return a value"));
			FType ValueType;
			Value = ExprRK(*R.Value, &ValueType);
			if (bTyped && !bVoid)
			{
				const FType Wanted = DeclaredType(CurrentFn->ReturnType);
				const FString What = FString::Printf(TEXT("%s()'s result"), *CurrentFn->Name);
				CheckFits(Wanted, ValueType, R.Span, What);
				if (NeedsCoerce(Wanted, ValueType)) Coerce(Wanted, ValueType, Value = AsReg(Value, R.Span), R.Span, What);
			}
		}
		else
		{
			if (bTyped && !bVoid)
			{
				Error(R.Span, FString::Printf(TEXT("%s() must return a %s value here"), *CurrentFn->Name, *CurrentFn->ReturnType.ToString()));
			}
			Value = KValue(FSwagValue());
		}
		Emit(R.Span, ESwagOp::Return, Value);
		FreeTo(Mark);
	}

	// ---- expressions -------------------------------------------------------

	/** A plain literal, as a constant (no instruction). False for anything else. */
	bool Literal(const FSwagExpr& E, FSwagValue& Out) const
	{
		switch (E.Kind)
		{
		case ESwagExpr::Int:    Out = FSwagValue::MakeInt(SwagCast<FSwagIntExpr>(E).Value); return true;
		case ESwagExpr::Float:  Out = FSwagValue::MakeFloat(SwagCast<FSwagFloatExpr>(E).Value); return true;
		case ESwagExpr::String: Out = FSwagValue::MakeString(SwagCast<FSwagStringExpr>(E).Value); return true;
		case ESwagExpr::Bool:   Out = FSwagValue::MakeBool(SwagCast<FSwagBoolExpr>(E).Value); return true;
		case ESwagExpr::Null:   Out = FSwagValue(); return true;
		default:                return false;
		}
	}

	/** A register holding E's value: a local's own register (no copy), else a new temporary. */
	int32 ExprReg(const FSwagExpr& E, FType* OutType = nullptr)
	{
		if (E.Kind == ESwagExpr::Name)
		{
			if (const int32 Slot = FindLocal(SwagCast<FSwagNameExpr>(E).Name); Slot != INDEX_NONE)
			{
				Locals[Slot].bRead = true;
				if (OutType) *OutType = Locals[Slot].Type;
				return Slot;
			}
		}
		const int32 Reg = Alloc();
		const FType Type = Expr(E, Reg);
		if (OutType) *OutType = Type;
		return Reg;
	}

	/** An RK operand for E: literals become constants, locals their register, the rest a temporary. */
	int32 ExprRK(const FSwagExpr& E, FType* OutType = nullptr)
	{
		FSwagValue Value;
		if (Literal(E, Value))
		{
			if (OutType) *OutType = TypeOfValue(Value);
			return KValue(MoveTemp(Value));
		}
		return ExprReg(E, OutType);
	}

	/** Works out E into register Dst and says what type it is. Temporaries it needs are above Top, and freed again. */
	FType Expr(const FSwagExpr& E, int32 Dst)
	{
		FSwagValue Value;
		if (Literal(E, Value))
		{
			const FType Type = TypeOfValue(Value);
			Emit(E.Span, ESwagOp::LoadK, Dst, AddConst(MoveTemp(Value)));
			return Type;
		}
		const int32 Mark = Top;
		FType Type;
		switch (E.Kind)
		{
		case ESwagExpr::Me:     Emit(E.Span, ESwagOp::Me, Dst); break; // whoever cast the spell: only known when it runs
		case ESwagExpr::Name:   Type = NameExpr(SwagCast<FSwagNameExpr>(E), Dst); break;
		case ESwagExpr::Call:   Type = CallExpr(SwagCast<FSwagCallExpr>(E), Dst); break;
		case ESwagExpr::Method: Type = MethodExpr(SwagCast<FSwagMethodExpr>(E), Dst); break;

		case ESwagExpr::Interp:
		{
			// "n is {n}": every part into its own register, then one Concat (one string made, not one per part)
			const TArray<FSwagExprPtr>& Parts = SwagCast<FSwagInterpExpr>(E).Parts;
			const int32 First = Top;
			for (const FSwagExprPtr& Part : Parts) Expr(*Part, Alloc());
			Emit(E.Span, ESwagOp::Concat, Dst, First, Parts.Num());
			Type = FType::Of(FType::EKind::String);
			break;
		}
		case ESwagExpr::Unary:
		{
			const FSwagUnaryExpr& U = SwagCast<FSwagUnaryExpr>(E);
			FType Operand;
			const int32 Reg = ExprRK(*U.Operand, &Operand);
			if (U.Op == ESwagUnary::Neg)
			{
				if (!Operand.IsDynamic() && !Operand.IsNumber()) Error(E.Span, FString::Printf(TEXT("Can't make %s negative"), *Operand.Described()));
				Type = Operand.IsNumber() ? Operand : FType::Dyn();
			}
			else
			{
				RequireBool(Operand, E.Span, TEXT("not"));
				Type = FType::Of(FType::EKind::Bool);
			}
			Emit(E.Span, U.Op == ESwagUnary::Neg ? ESwagOp::Neg : ESwagOp::Not, Dst, Reg);
			break;
		}
		case ESwagExpr::Binary:
		{
			const FSwagBinaryExpr& B = SwagCast<FSwagBinaryExpr>(E);
			FType LeftType, RightType;
			const int32 Left = ExprRK(*B.Left, &LeftType);
			const int32 Right = ExprRK(*B.Right, &RightType);
			Type = BinaryType(B.Op, LeftType, RightType, E.Span);
			Emit(E.Span, ArithOp(B.Op, LeftType, RightType), Dst, Left, Right);
			break;
		}
		case ESwagExpr::Logical:
		{
			// a and b: Dst = a; if it's false we're done, else Dst = b
			const FSwagLogicalExpr& L = SwagCast<FSwagLogicalExpr>(E);
			const FType LeftType = Expr(*L.Left, Dst);
			RequireBool(LeftType, L.Left->Span, L.bAnd ? TEXT("and") : TEXT("or"));
			const int32 Skip = Emit(E.Span, ESwagOp::JumpIf, 0, Dst, L.bAnd ? 0 : 1);
			const FType RightType = Expr(*L.Right, Dst);
			RequireBool(RightType, L.Right->Span, L.bAnd ? TEXT("and") : TEXT("or"));
			Patch(Skip);
			Type = FType::Of(FType::EKind::Bool, LeftType.bExact && RightType.bExact);
			break;
		}
		case ESwagExpr::Ternary:
		{
			const FSwagTernaryExpr& T = SwagCast<FSwagTernaryExpr>(E);
			const int32 ToElse = CondJump(*T.Cond, false);
			const FType ThenType = Expr(*T.Then, Dst);
			const int32 ToEnd = Emit(E.Span, ESwagOp::Jump);
			Patch(ToElse);
			const FType ElseType = Expr(*T.Else, Dst);
			Patch(ToEnd);
			Type = Either(ThenType, ElseType, E.Span, TEXT("Both sides of ? :"));
			break;
		}
		case ESwagExpr::Coalesce:
		{
			const FSwagCoalesceExpr& C = SwagCast<FSwagCoalesceExpr>(E);
			const FType LeftType = Expr(*C.Left, Dst);
			const int32 Done = Emit(E.Span, ESwagOp::JumpIfNotNull, 0, Dst);
			const FType RightType = Expr(*C.Right, Dst);
			Patch(Done);
			FType LeftValue = LeftType;
			LeftValue.bNullable = false;
			Type = Either(LeftValue, RightType, E.Span, TEXT("Both sides of ??"));
			break;
		}
		case ESwagExpr::Unwrap:
			Type = Expr(*SwagCast<FSwagUnwrapExpr>(E).Operand, Dst);
			Emit(E.Span, ESwagOp::Unwrap, Dst);
			Type.bNullable = false;
			if (Type.Is(FType::EKind::Null)) Type = FType::Dyn();
			break;
		case ESwagExpr::Index:
		{
			const FSwagIndexExpr& I = SwagCast<FSwagIndexExpr>(E);
			FType ArrayType, IndexType;
			const int32 Array = ExprReg(*I.Target, &ArrayType);
			const int32 Index = ExprRK(*I.Index, &IndexType);
			Type = ItemType(ArrayType, IndexType, E.Span);
			Emit(E.Span, ESwagOp::Index, Dst, Array, Index);
			break;
		}
		case ESwagExpr::Array:
		{
			// An array holds one type: worked out from its items (and checked).
			const FSwagArrayExpr& A = SwagCast<FSwagArrayExpr>(E);
			const int32 First = Top;
			FType ItemsType = FType::Dyn();
			bool bAny = false;
			for (const FSwagExprPtr& Item : A.Items)
			{
				const FType ItemTypeHere = Expr(*Item, Alloc());
				if (!bAny) { ItemsType = ItemTypeHere; bAny = true; }
				else ItemsType = Either(ItemsType, ItemTypeHere, Item->Span, TEXT("Every item in an array"));
			}
			Emit(E.Span, ESwagOp::MakeArray, Dst, First, A.Items.Num());
			if (ItemsType.Is(FType::EKind::Null)) ItemsType = FType::Dyn(); // [null, null]: nothing to go on
			Type = ItemsType;
			++Type.Dims;
			Type.bNullable = false;
			break;
		}
		case ESwagExpr::Map:
		{
			// ["gold": 10, "wood": 3]: keys and values each hold one type, like an array's items.
			const FSwagMapExpr& M = SwagCast<FSwagMapExpr>(E);
			const int32 First = Top;
			FType KeyType = FType::Dyn(), ValueType = FType::Dyn();
			for (int32 i = 0; i < M.Keys.Num(); ++i)
			{
				const FType K = Expr(*M.Keys[i], Alloc());
				const FType V = Expr(*M.Values[i], Alloc());
				CheckKey(i ? KeyType : FType::Dyn(), K, M.Keys[i]->Span);
				KeyType = i ? Either(KeyType, K, M.Keys[i]->Span, TEXT("Every key in a map")) : K;
				ValueType = i ? Either(ValueType, V, M.Values[i]->Span, TEXT("Every value in a map")) : V;
			}
			Emit(E.Span, ESwagOp::MakeMap, Dst, First, M.Keys.Num());
			if (KeyType.Is(FType::EKind::Null)) KeyType = FType::Dyn();
			if (ValueType.Is(FType::EKind::Null)) ValueType = FType::Dyn(); // ["a": null]: nothing to go on
			Type = FType::MapOf(KeyType, ValueType);
			break;
		}
		default:
			break;
		}
		FreeTo(Mark);
		return Type;
	}

	FType NameExpr(const FSwagNameExpr& N, int32 Dst)
	{
		if (const int32 Slot = FindLocal(N.Name); Slot != INDEX_NONE)
		{
			Locals[Slot].bRead = true;
			if (Slot != Dst) Emit(N.Span, ESwagOp::Move, Dst, Slot);
			return Locals[Slot].Type;
		}
		if (const FGlobal* G = FindGlobal(N.Name, N.Span, true))
		{
			Emit(N.Span, ESwagOp::GetGlobal, Dst, G->Slot);
			return G->bTypeSet ? G->Type : FType::Dyn(); // not given a value yet in the code compiled so far: unknown
		}
		if (IsDeviceName(N.Name))
		{
			Emit(N.Span, ESwagOp::LoadK, Dst, AddConst(FSwagValue::MakeDevice(FName(*N.Name))));
			return FType::Of(FType::EKind::Device);
		}
		FType Result;
		if (EmitCall(N.Name, N.Span, NoArgs, nullptr, false, Dst, &Result)) return Result; // a bare function name calls it
		FSwagValue Color;
		if (SwagColor::FromName(N.Name, Color)) // red, warmwhite: after variables, devices and functions, so any of those may reuse the name
		{
			Emit(N.Span, ESwagOp::LoadK, Dst, AddConst(MoveTemp(Color)));
			return FType::Of(FType::EKind::Color);
		}
		if (Mod().Enums.Contains(N.Name))
		{
			Error(N.Span, FString::Printf(TEXT("'%s' is an enum - use one of its values, like %s.%s"), *N.Name, *N.Name, *Mod().Enums[N.Name]->Members[0]));
			return FType::Dyn();
		}
		if (Mod().Aliases.Contains(N.Name))
		{
			Error(N.Span, FString::Printf(TEXT("'%s' is a library - use what's in it, like: %s.someFunction()"), *N.Name, *N.Name));
			return FType::Dyn();
		}
		if (InLibrary() && Schema.HasDevice(FName(*N.Name)))
		{
			Error(N.Span, FString::Printf(TEXT("Libraries can't use devices by name - take '%s' as a parameter instead, like: void flash(light)"), *N.Name));
			return FType::Dyn();
		}
		Error(N.Span, FString::Printf(TEXT("I don't know what '%s' is - no variable, device or function has that name%s%s"),
			*N.Name, *DidYouMean(N.Name, NameCandidates()), *ReachHint(N.Name)));
		return FType::Dyn();
	}

	FType CallExpr(const FSwagCallExpr& C, int32 Dst)
	{
		FType Result;
		if (EmitCall(C.Callee, C.Span, C.Args, nullptr, false, Dst, &Result)) return Result;
		if (IsVariable(C.Callee))
		{
			FString Hint;
			if (C.Args.Num() == 1 && C.Args[0]->Kind == ESwagExpr::Unary && SwagCast<FSwagUnaryExpr>(*C.Args[0]).Op == ESwagUnary::Neg)
			{
				Hint = FString::Printf(TEXT(" - to subtract, put spaces on both sides: %s - 1"), *C.Callee);
			}
			Error(C.Span, FString::Printf(TEXT("'%s' is a variable, not a function%s"), *C.Callee, *Hint));
			return FType::Dyn();
		}
		if (IsDeviceName(C.Callee))
		{
			Error(C.Span, FString::Printf(TEXT("'%s' is a device - call one of its functions, like %s.toggle"), *C.Callee, *C.Callee));
			return FType::Dyn();
		}
		Error(C.Span, FString::Printf(TEXT("I don't know a function called '%s'%s"), *C.Callee, *DidYouMean(C.Callee, FunctionCandidates())));
		return FType::Dyn();
	}

	FType MethodExpr(const FSwagMethodExpr& M, int32 Dst)
	{
		FType Result;
		if (LibraryMember(M, Dst, Result)) return Result;
		if (TypedDeviceCall(M, Dst, Result)) return Result;
		if (M.Target->Kind == ESwagExpr::Name)
		{
			const FString& TargetName = SwagCast<FSwagNameExpr>(*M.Target).Name;
			// Mode.Off - types and variables live in separate namespaces, so this works next to a variable `mode`
			if (const FSwagEnumStmt* const* Enum = Mod().Enums.Find(TargetName))
			{
				const bool bIsMember = (*Enum)->Members.ContainsByPredicate([&M](const FString& V) { return V.Equals(M.Method, ESearchCase::IgnoreCase); });
				if (bIsMember || !IsVariable(TargetName)) return EnumValue(**Enum, M, Dst);
			}
			if (!IsVariable(TargetName))
			{
				// A device in the room that has this function: checked now, not at runtime
				if (IsDeviceName(TargetName))
				{
					const FName Device(*TargetName);
					const int32 Arity = Schema.MethodArity(Device, FName(*M.Method));
					if (Arity != INDEX_NONE)
					{
						if (Arity != M.Args.Num()) Error(M.Span, ArityMessage(TargetName + TEXT(".") + M.Method, Arity, Arity, M.Args.Num()));
						return DeviceCall(M, Dst);
					}
					FString Getter;
					if (M.Args.IsEmpty() && ResolveGetter(Device, M.Method, Getter))
					{
						return DeviceCall(M, Dst, &Getter); // lamp.level -> GetLevel()
					}
					if (!Mod().Functions.Contains(M.Method) && Swag::FindBuiltin(M.Method) == INDEX_NONE)
					{
						TArray<FName> Known;
						Schema.MethodNames(Device, Known);
						Error(M.Span, FString::Printf(TEXT("'%s' doesn't have a function called '%s'%s"),
							*TargetName, *M.Method, *DidYouMean(M.Method, ToStrings(Known))));
						return FType::Dyn();
					}
				}
			}
		}
		// Dot-call sugar finds functions here first, then in imported libraries: plant.dry works after `import lib.garden`.
		const bool bLocal = Mod().Functions.Contains(M.Method) || Swag::FindBuiltin(M.Method) != INDEX_NONE;
		const int32* Imported = bLocal ? nullptr : FindImportedFunction(M.Method, M.Span);

		// p.x with a function also called x: a struct's field wins, otherwise it's x(p). Decided when it runs.
		if (M.Args.IsEmpty() && (bLocal || Imported))
		{
			const int32 Base = CallBase(Dst);
			const FType TargetType = Expr(*M.Target, Base);
			const int32 SafeJump = M.bSafe ? Emit(M.Span, ESwagOp::JumpIfNull, 0, Base) : INDEX_NONE;
			const int32 FieldJump = Emit(M.Span, ESwagOp::JumpIfField, 0, Base, AddName(M.Method));
			FType CallResult;
			EmitCall(M.Method, M.Span, M.Args, M.Target.Get(), false, Base, &CallResult, Imported, Base, &TargetType);
			Patch(FieldJump);
			Patch(SafeJump);
			FinishCall(M.Span, Base, Dst);
			// Which one runs is decided at runtime - unless the target's type says it's a struct with that field
			const FType Field = TargetType.Is(FType::EKind::Struct) ? FieldType(TargetType.Name, M.Method) : FType::Dyn();
			const bool bHasField = TargetType.Is(FType::EKind::Struct) && FindField(TargetType.Name, M.Method) != INDEX_NONE;
			FType Out = bHasField ? Field : (TargetType.IsDynamic() ? FType::Dyn() : CallResult);
			if (M.bSafe) Out.bNullable = true;
			return Out;
		}
		// Dot-call sugar: target.f args == f(target, args)
		if (EmitCall(M.Method, M.Span, M.Args, M.Target.Get(), M.bSafe, Dst, &Result, Imported)) return Result;
		// A struct's field, or a device held in a variable (checked when it runs)
		return DeviceCall(M, Dst);
	}

	/**
	 * door.open(who) / door.isOpen with door a variable of a described device type (arg Door door, Player p):
	 * checked against what the type offers - the function, how many values, their types and what comes back.
	 * False if M isn't that (or the type isn't described: then it's checked when it runs, as before).
	 */
	bool TypedDeviceCall(const FSwagMethodExpr& M, int32 Dst, FType& OutType)
	{
		if (M.Target->Kind != ESwagExpr::Name) return false;
		const FString& TargetName = SwagCast<FSwagNameExpr>(*M.Target).Name;
		const FType* Type = VariableType(TargetName);
		if (!Type || !Type->Is(FType::EKind::Device) || Type->Name.IsEmpty()) return false;
		const FString TypeName = Type->Name; // a copy: compiling may add locals and move the one Type points at
		const FSwagTypeInfo* Info = TypeInfoOf(TypeName);
		if (!Info) return false;

		const FSwagFunctionInfo* Fn = Info->FindFunction(FName(*M.Method));
		const FString Getter = TEXT("get") + M.Method;
		const bool bGetter = !Fn && M.Args.IsEmpty() && (Fn = Info->FindFunction(FName(*Getter))) != nullptr; // door.isOpen -> getIsOpen()
		if (!Fn)
		{
			if (Mod().Functions.Contains(M.Method) || Swag::FindBuiltin(M.Method) != INDEX_NONE) return false; // dot-call sugar: open(door)
			TArray<FString> Known;
			for (const FSwagFunctionInfo& F : Info->Functions) Known.Add(F.Name.ToString());
			Error(M.Span, FString::Printf(TEXT("'%s' is a %s, which has no function called '%s'%s"), *TargetName, *TypeName, *M.Method, *DidYouMean(M.Method, Known)));
			OutType = FType::Dyn();
			return true;
		}
		if (Fn->bAsync)
		{
			Error(M.Span, FString::Printf(TEXT("%s() is async (it can wait), so other scripts can't call it - it would have to finish right away"), *Fn->Name.ToString()));
		}
		const int32 Max = Fn->Params.Num();
		const int32 Min = Fn->RequiredParams == INDEX_NONE ? Max : Fn->RequiredParams;
		if (M.Args.Num() < Min || M.Args.Num() > Max) Error(M.Span, ArityMessage(TargetName + TEXT(".") + Fn->Name.ToString() + TEXT("()"), Min, Max, M.Args.Num()));
		OutType = DeviceCall(M, Dst, bGetter ? &Getter : nullptr, Fn);
		return true;
	}

	/** The one imported library that has a public function Name, for dot-calls. Null if none - or if several (an error). */
	const int32* FindImportedFunction(const FString& Name, const FSwagSpan& Span)
	{
		const int32* Found = nullptr;
		const FModule* FoundIn = nullptr;
		for (const TPair<FString, int32>& Alias : Mod().Aliases)
		{
			const FModule& Lib = *Modules[Alias.Value];
			const int32* Fn = Lib.ExportFunctions.Find(Name);
			if (!Fn || &Lib == FoundIn) continue;
			if (Found)
			{
				Error(Span, FString::Printf(TEXT("'%s' is in both %s and %s - pick one by writing it out, like: library.%s(x)"),
					*Name, *FoundIn->Path, *Lib.Path, *Name));
				return nullptr;
			}
			Found = Fn;
			FoundIn = &Lib;
		}
		return Found;
	}

	/** blink.flash(lamp, 3) and blink.Mode.Off, for `import lib.blink`. False if M isn't one of those. */
	bool LibraryMember(const FSwagMethodExpr& M, int32 Dst, FType& OutType)
	{
		auto AliasOf = [this](const FSwagExpr& E) -> const FModule*
		{
			if (E.Kind != ESwagExpr::Name) return nullptr;
			const FString& Name = SwagCast<FSwagNameExpr>(E).Name;
			const int32* Lib = IsVariable(Name) ? nullptr : Mod().Aliases.Find(Name);
			return Lib ? Modules[*Lib].Get() : nullptr;
		};

		// blink.Mode.Off
		if (M.Target->Kind == ESwagExpr::Method)
		{
			const FSwagMethodExpr& Inner = SwagCast<FSwagMethodExpr>(*M.Target);
			const FModule* Lib = Inner.Args.IsEmpty() ? AliasOf(*Inner.Target) : nullptr;
			const FSwagEnumStmt* const* Enum = Lib ? Lib->ExportEnums.Find(Inner.Method) : nullptr;
			if (!Enum) return false;
			OutType = EnumValue(**Enum, M, Dst);
			return true;
		}

		const FModule* Lib = AliasOf(*M.Target);
		if (!Lib) return false;
		OutType = FType::Dyn();
		if (const int32* Fn = Lib->ExportFunctions.Find(M.Method))
		{
			EmitCall(M.Method, M.Span, M.Args, nullptr, false, Dst, &OutType, Fn);
		}
		else if (const int32* St = Lib->ExportStructs.Find(M.Method))
		{
			OutType = EmitNewStruct(*St, M.Span, M.Args, nullptr, Dst); // garden.Plant("fern")
		}
		else if (Lib->ExportEnums.Contains(M.Method))
		{
			Error(M.Span, FString::Printf(TEXT("'%s' is an enum - use one of its values, like %s.%s.%s"),
				*M.Method, *SwagCast<FSwagNameExpr>(*M.Target).Name, *M.Method, *(*Lib->ExportEnums.Find(M.Method))->Members[0]));
		}
		else if (M.Method.StartsWith(TEXT("_")) && (Lib->Functions.Contains(M.Method) || Lib->Structs.Contains(M.Method)))
		{
			Error(M.Span, FString::Printf(TEXT("'%s' is private to %s (names starting with _ stay inside their library)"), *M.Method, *Lib->Path));
		}
		else
		{
			TArray<FString> Known;
			Lib->ExportFunctions.GenerateKeyArray(Known);
			Error(M.Span, FString::Printf(TEXT("%s has no function called '%s'%s"), *Lib->Path, *M.Method, *DidYouMean(M.Method, Known)));
		}
		return true;
	}

	/** A device's function, or a struct's field (CallMethod does both). */
	FType DeviceCall(const FSwagMethodExpr& M, int32 Dst, const FString* MethodOverride = nullptr, const FSwagFunctionInfo* Known = nullptr)
	{
		const FString Method = MethodOverride ? *MethodOverride : M.Method;
		const int32 Base = CallBase(Dst);
		const FType TargetType = Expr(*M.Target, Base);
		const int32 SafeJump = M.bSafe ? Emit(M.Span, ESwagOp::JumpIfNull, 0, Base) : INDEX_NONE;

		// What it gives back, if the compiler can tell: a struct's field type, or what the device says its function returns
		FType Out = FType::Dyn();
		FSwagFunctionInfo Info;
		const bool bNamedDevice = M.Target->Kind == ESwagExpr::Name && !IsVariable(SwagCast<FSwagNameExpr>(*M.Target).Name)
			&& IsDeviceName(SwagCast<FSwagNameExpr>(*M.Target).Name);
		if (Known) Info = *Known;
		const bool bDescribed = Known || (bNamedDevice && Schema.DescribeMethod(FName(*SwagCast<FSwagNameExpr>(*M.Target).Name), FName(*Method), Info));
		if (TargetType.Is(FType::EKind::Struct))
		{
			Out = MemberType(TargetType, M.Method, M.Span);
			if (!M.Args.IsEmpty() && FindField(TargetType.Name, M.Method) != INDEX_NONE)
			{
				Error(M.Span, FString::Printf(TEXT("'%s' is a field of %s, not a function - read it like: x.%s"), *M.Method, *TargetType.Name, *M.Method));
			}
		}
		else if (!TargetType.IsDynamic() && !TargetType.Is(FType::EKind::Device))
		{
			Error(M.Span, TargetType.Is(FType::EKind::Null)
				? FString::Printf(TEXT("Can't call '%s' on null"), *M.Method)
				: FString::Printf(TEXT("%s has no '%s' - only devices and structs have things you can use with a dot"), *TargetType.Described(), *M.Method));
		}
		else if (bDescribed)
		{
			Out = InfoType(Info.ReturnType);
		}

		for (int32 i = 0; i < M.Args.Num(); ++i)
		{
			const FType ArgType = Expr(*M.Args[i], Alloc());
			if (!bDescribed || !Info.Params.IsValidIndex(i)) continue;
			const FSwagParamInfo& Param = Info.Params[i];
			const FType Wanted = Param.Type != FSwagValue::EType::Null ? TypeOfRuntime(Param.Type) : Param.TypeName.IsEmpty() ? FType::Dyn() : InfoType(Param.TypeName);
			if (!Wanted.IsDynamic()) CheckFits(Wanted, ArgType, M.Args[i]->Span, FString::Printf(TEXT("%s's '%s'"), *Method, *Param.Name.ToString()));
		}
		Emit(M.Span, ESwagOp::CallMethod, Base, AddName(Method), M.Args.Num());
		Patch(SafeJump);
		FinishCall(M.Span, Base, Dst);
		Out.bExact = false; // a device or a field: the compiler can't vouch for what's actually there
		if (M.bSafe) Out.bNullable = true;
		return Out;
	}

	FType EnumValue(const FSwagEnumStmt& Enum, const FSwagMethodExpr& M, int32 Dst)
	{
		const FString* Member = Enum.Members.FindByPredicate([&M](const FString& V) { return V.Equals(M.Method, ESearchCase::IgnoreCase); });
		if (!Member)
		{
			Error(M.Span, FString::Printf(TEXT("%s has no value called '%s'%s"), *Enum.Name, *M.Method, *DidYouMean(M.Method, Enum.Members)));
			return FType::Dyn();
		}
		if (!M.Args.IsEmpty()) Error(M.Span, TEXT("Enum values can't be called"));
		Emit(M.Span, ESwagOp::LoadK, Dst, AddConst(FSwagValue::MakeEnum(FName(*Enum.Name), FName(**Member))));
		return FType::Named(FType::EKind::Enum, Enum.Name);
	}

	/**
	 * Calls a script function or builtin by name, result into Dst; false if Name is none of those.
	 * Receiver (dot-call sugar) becomes the first argument. Missing arguments get their defaults here.
	 * ReceiverReg: the receiver is already in that register (the call's base), from a JumpIfField test.
	 */
	bool EmitCall(const FString& Name, const FSwagSpan& Span, const TArray<FSwagExprPtr>& Args, const FSwagExpr* Receiver, bool bSafe,
		int32 Dst, FType* OutType, const int32* KnownFunction = nullptr, int32 ReceiverReg = INDEX_NONE, const FType* ReceiverType = nullptr)
	{
		if (!KnownFunction && ReceiverReg == INDEX_NONE)
		{
			if (const int32* St = Mod().Structs.Find(Name))
			{
				const FType Made = EmitNewStruct(*St, Span, Args, Receiver, Dst);
				if (OutType) *OutType = Made;
				return true;
			}
		}
		const int32* FnIndex = KnownFunction ? KnownFunction : Mod().Functions.Find(Name);
		const int32 Builtin = FnIndex ? INDEX_NONE : Swag::FindBuiltin(Name);
		if (!FnIndex && Builtin == INDEX_NONE) return false;

		// The arguments go in consecutive registers from Base: the receiver first, if there is one.
		const int32 Argc = Args.Num() + (Receiver ? 1 : 0);
		const int32 Base = ReceiverReg != INDEX_NONE ? ReceiverReg : CallBase(Dst);
		const FSig Signature = FnIndex ? Sig(*FnIndex) : FSig(); // a copy (argument calls may add more); before defaults are read: it fixes 1 -> 1.0 for float params
		TArray<FType> ArgTypes;
		int32 SafeJump = INDEX_NONE;
		int32 Next = 0; // arguments placed so far
		if (Receiver)
		{
			if (ReceiverReg == INDEX_NONE)
			{
				ArgTypes.Add(Expr(*Receiver, Base));
				if (bSafe) SafeJump = Emit(Span, ESwagOp::JumpIfNull, 0, Base);
			}
			else
			{
				ArgTypes.Add(ReceiverType ? *ReceiverType : FType::Dyn());
			}
			Next = 1;
		}
		auto ArgReg = [&]() { return Next++ == 0 ? Base : Alloc(); };
		for (const FSwagExprPtr& Arg : Args) ArgTypes.Add(Expr(*Arg, ArgReg()));

		if (FnIndex)
		{
			const int32 Index = *FnIndex;
			const int32 Arity = P->Functions[Index].Arity;
			const int32 Required = P->Functions[Index].Required;
			if (Argc < Required || Argc > Arity) Error(Span, ArityMessage(Name + TEXT("()"), Required, Arity, Argc));
			// Typed parameters: check what's passed, and make sure the function gets exactly that type (it relies on it)
			for (int32 i = 0; i < FMath::Min(Argc, Arity); ++i)
			{
				const FType& Wanted = Signature.Params[i];
				const FString What = FString::Printf(TEXT("%s()'s '%s'"), *Name, *Signature.ParamNames[i]);
				const FSwagSpan& ArgSpan = (Receiver && i == 0) ? Span : Args[i - (Receiver ? 1 : 0)]->Span;
				CheckFits(Wanted, ArgTypes[i], ArgSpan, What);
				Coerce(Wanted, ArgTypes[i], Base + i, ArgSpan, What);
			}
			if (OutType) *OutType = Signature.Return;
			for (int32 i = Argc; i < Arity; ++i)
			{
				if (P->Functions[Index].Defaults.IsValidIndex(i - Required))
				{
					Emit(Span, ESwagOp::LoadK, ArgReg(), AddConst(P->Functions[Index].Defaults[i - Required]));
				}
			}
			Emit(Span, ESwagOp::Call, Index, Base, FMath::Max(Argc, Arity));
		}
		else
		{
			const FSwagBuiltinInfo& Info = Swag::GetBuiltin(Builtin);
			if (Argc < Info.MinArgs || (Info.MaxArgs >= 0 && Argc > Info.MaxArgs))
			{
				Error(Span, ArityMessage(FString(Info.Name), Info.MinArgs, Info.MaxArgs, Argc));
			}
			const ESwagBuiltin Which = static_cast<ESwagBuiltin>(Builtin);
			if (Which == ESwagBuiltin::Add && ArgTypes.Num() == 2 && ArgTypes[0].IsArray()) // lights.add lamp: an array still holds one type
			{
				CheckFits(ArgTypes[0].Element(), ArgTypes[1], Span, TEXT("Each item of this array"));
			}
			if (Which == ESwagBuiltin::Add && !ArgTypes.IsEmpty() && ArgTypes[0].IsMap())
			{
				Error(Span, TEXT("Maps don't use add - set a key instead: stock[\"gold\"] = 10"));
			}
			if ((Which == ESwagBuiltin::Has || Which == ESwagBuiltin::Remove) && ArgTypes.Num() == 2 && ArgTypes[0].IsMap())
			{
				CheckKey(*ArgTypes[0].Key, ArgTypes[1], Span);
			}
			if ((Which == ESwagBuiltin::Has || Which == ESwagBuiltin::Keys || Which == ESwagBuiltin::Values)
				&& !ArgTypes.IsEmpty() && !ArgTypes[0].IsDynamic() && !ArgTypes[0].IsMap())
			{
				Error(Span, FString::Printf(TEXT("%s needs a map, but this is %s"), Info.Name, *ArgTypes[0].Described()));
			}
			Emit(Span, ESwagOp::CallBuiltin, Base, Builtin, Argc);
			if (OutType) *OutType = BuiltinType(Which, ArgTypes);
		}
		Patch(SafeJump);
		if (OutType && bSafe) OutType->bNullable = true;
		if (ReceiverReg == INDEX_NONE) FinishCall(Span, Base, Dst);
		else FreeTo(Base + 1); // the caller (a JumpIfField test) moves the result on
		return true;
	}

	// ---- types -------------------------------------------------------------

	/** A function's parameter and result types, worked out the first time it's needed (in its own module). */
	struct FSig
	{
		bool bResolved = false;
		TArray<FType> Params;
		TArray<FString> ParamNames;
		FType Return;
	};
	TArray<FSig> Sigs; // parallel to P->Functions

	const FSig& Sig(int32 Index)
	{
		if (Sigs.Num() <= Index) Sigs.SetNum(Index + 1);
		FSig& S = Sigs[Index];
		if (S.bResolved) return S;
		S.bResolved = true;
		TGuardValue<int32> InModule(Cur, CallableModule[Index]);
		const FSwagFnStmt& Fn = SwagCast<FSwagFnStmt>(*Callables[Index]);
		FSwagFunction& F = P->Functions[Index];
		for (int32 i = 0; i < Fn.Params.Num(); ++i)
		{
			const FSwagParam& Param = Fn.Params[i];
			CheckKnownType(Param.Type, Param.Span);
			const FType Type = Param.Type.IsUntyped() ? FType::Dyn() : DeclaredType(Param.Type);
			S.Params.Add(Type);
			S.ParamNames.Add(Param.Name);
			const int32 DefaultIndex = i - F.Required;
			if (F.Defaults.IsValidIndex(DefaultIndex)) // the default must fit too; float x = 1 stores 1.0
			{
				FSwagValue& Default = F.Defaults[DefaultIndex];
				CheckFits(Type, TypeOfValue(Default), Param.Span, Quoted(Param.Name));
				if (Type.Is(FType::EKind::Float) && Default.Type == FSwagValue::EType::Int) Default = FSwagValue::MakeFloat(static_cast<double>(Default.I));
			}
		}
		CheckKnownType(Fn.ReturnType, Fn.Span);
		if (Fn.ReturnType.IsUntyped()) S.Return = FType::Dyn();
		else if (Fn.ReturnType.IsVoid()) S.Return = FType::Of(FType::EKind::Null);
		else S.Return = DeclaredType(Fn.ReturnType); // exact for ints and floats: every return is checked
		return S;
	}

	static FString Quoted(const FString& Name) { return FString::Printf(TEXT("'%s'"), *Name); }

	/** A written type (int, float[], Plant, Mode, Lamp). Names that aren't builtins, structs or enums are device types. */
	FType TypeFromRef(const FSwagTypeRef& Ref) const
	{
		using EKind = FType::EKind;
		if (Ref.IsUntyped()) return FType::Dyn();
		FType T;
		if (Ref.IsMap() || Ref.Name.Equals(TEXT("map"), ESearchCase::IgnoreCase)) // map<string, int>, or plain map: map<any, any>
		{
			T = Ref.IsMap() ? FType::MapOf(TypeFromRef(*Ref.Key), TypeFromRef(*Ref.Value)) : FType::MapOf(FType::Dyn(), FType::Dyn());
			T.Dims = Ref.ArrayDims;
			return T;
		}
		static const TPair<const TCHAR*, EKind> Builtins[] = {
			{ TEXT("int"), EKind::Int }, { TEXT("float"), EKind::Float }, { TEXT("bool"), EKind::Bool },
			{ TEXT("string"), EKind::String }, { TEXT("color"), EKind::Color }, { TEXT("void"), EKind::Null },
		};
		bool bFound = false;
		for (const auto& B : Builtins)
		{
			if (Ref.Name.Equals(B.Key, ESearchCase::IgnoreCase)) { T = FType::Of(B.Value); bFound = true; break; }
		}
		if (!bFound)
		{
			if (StructIndex(Ref.Name) != INDEX_NONE) T = FType::Named(EKind::Struct, Ref.Name);
			else if (Mod().Enums.Contains(Ref.Name)) T = FType::Named(EKind::Enum, Ref.Name);
			else T = FType::Named(EKind::Device, Ref.Name.Equals(TEXT("device"), ESearchCase::IgnoreCase) ? FString() : Ref.Name);
		}
		T.Dims = Ref.ArrayDims;
		T.bNullable = false;
		return T;
	}

	/** The type of a variable, parameter or result declared with Ref: ints, floats, bools and colors are kept exact. */
	FType DeclaredType(const FSwagTypeRef& Ref) const
	{
		FType T = TypeFromRef(Ref);
		T.bExact = T.IsPrimitive();
		return T;
	}

	int32 StructIndex(const FString& Name) const
	{
		if (const int32* Here = Mod().Structs.Find(Name)) return *Here;
		for (const TUniquePtr<FModule>& M : Modules) // a struct from a library, met through a value (garden.Plant)
		{
			if (const int32* There = M->Structs.Find(Name)) return *There;
		}
		return INDEX_NONE;
	}

	int32 FindField(const FString& StructName, const FString& Field) const
	{
		const int32 Index = StructIndex(StructName);
		return Index == INDEX_NONE ? INDEX_NONE : P->Structs[Index].FieldIndex(FName(*Field));
	}

	FType FieldType(const FString& StructName, const FString& Field)
	{
		const int32 Index = StructIndex(StructName);
		if (Index == INDEX_NONE) return FType::Dyn();
		ResolveStructDefaults(Index);
		const int32 F = P->Structs[Index].FieldIndex(FName(*Field));
		if (F == INDEX_NONE || !StructInfos[Index].FieldTypes.IsValidIndex(F)) return FType::Dyn();
		FType T = StructInfos[Index].FieldTypes[F];
		T.bExact = false; // fields can be written through untyped variables the compiler can't check
		return T;
	}

	/** x.name where x's type is known: the field's type, or an error if a struct has no such field. */
	FType MemberType(const FType& Target, const FString& Member, const FSwagSpan& Span)
	{
		if (!Target.Is(FType::EKind::Struct)) return FType::Dyn();
		const int32 Index = StructIndex(Target.Name);
		if (Index == INDEX_NONE) return FType::Dyn();
		if (P->Structs[Index].FieldIndex(FName(*Member)) == INDEX_NONE)
		{
			Error(Span, NoFieldMessage(P->Structs[Index], FName(*Member)));
			return FType::Dyn();
		}
		return FieldType(Target.Name, Member);
	}

	/** a[i] / m[key]: checks both sides and gives the item type (for a map: its value type, or null when the key isn't there). */
	FType ItemType(const FType& Array, const FType& Index, const FSwagSpan& Span)
	{
		if (Array.IsMap())
		{
			CheckKey(*Array.Key, Index, Span);
			FType T = *Array.Value;
			if (!T.IsDynamic()) T.bNullable = true;
			return T;
		}
		if (!Array.IsDynamic() && !Array.IsArray())
		{
			Error(Span, FString::Printf(TEXT("Only arrays and maps can use [ ], but this is %s"), *Array.Described()));
			return FType::Dyn();
		}
		if (Array.IsDynamic()) // an array or a map: which is only known when it runs
		{
			if (!Index.IsKeyType()) Error(Span, FString::Printf(TEXT("[ ] needs an int (arrays) or a key (maps), but this is %s"), *Index.Described()));
			return FType::Dyn();
		}
		if (!Index.IsDynamic() && !Index.Is(FType::EKind::Int))
		{
			Error(Span, FString::Printf(TEXT("An array index must be an int, but this is %s"), *Index.Described()));
		}
		return Array.Element();
	}

	/** A key going into (or looked up in) a map whose keys are KeyType. */
	void CheckKey(const FType& KeyType, const FType& Key, const FSwagSpan& Span)
	{
		if (Key.Is(FType::EKind::Null)) Error(Span, TEXT("A map key can't be null"));
		else if (!Key.IsKeyType())
		{
			Error(Span, FString::Printf(TEXT("A map key must be text, a whole number, true/false, an enum value or a device - not %s"), *Key.Described()));
		}
		else if (!FType::Compatible(KeyType, Key))
		{
			Error(Span, FString::Printf(TEXT("This map's keys are %s, so the key can't be %s"), *KeyType.ToString(), *Key.Described()));
		}
	}

	static FType TypeOfRuntime(FSwagValue::EType Type)
	{
		using EKind = FType::EKind;
		switch (Type)
		{
		case FSwagValue::EType::Bool:   return FType::Of(EKind::Bool);
		case FSwagValue::EType::Int:    return FType::Of(EKind::Int);
		case FSwagValue::EType::Float:  return FType::Of(EKind::Float);
		case FSwagValue::EType::String: return FType::Of(EKind::String);
		case FSwagValue::EType::Color:  return FType::Of(EKind::Color);
		default:                        return FType::Dyn();
		}
	}

	/** What a builtin gives back, from what it was given. Exact only where the builtin always makes that type. */
	static FType BuiltinType(ESwagBuiltin Which, const TArray<FType>& Args)
	{
		using EKind = FType::EKind;
		auto AllAre = [&Args](EKind Kind)
		{
			for (const FType& A : Args) if (!A.Is(Kind)) return false;
			return !Args.IsEmpty();
		};
		auto NumberResult = [&]() // min, max, clamp, abs: hand back one of their inputs
		{
			if (Args.Num() == 1 && Args[0].IsArray()) return Args[0].Element();
			if (AllAre(EKind::Int)) return FType::Of(EKind::Int, false);
			if (AllAre(EKind::Float)) return FType::Of(EKind::Float, false);
			return FType::Dyn();
		};
		switch (Which)
		{
		case ESwagBuiltin::Print: case ESwagBuiltin::Wait: case ESwagBuiltin::Assert:
		case ESwagBuiltin::Add: case ESwagBuiltin::Remove:
			return FType::Of(EKind::Null);
		case ESwagBuiltin::Random:
			if (Args.IsEmpty()) return FType::Of(EKind::Float);
			if (AllAre(EKind::Int)) return FType::Of(EKind::Int, false);
			return FType::Of(EKind::Float, false);
		case ESwagBuiltin::Find:
		{
			FType T = FType::Of(EKind::Device, false);
			T.bNullable = true; // null when nothing has that name
			return T;
		}
		case ESwagBuiltin::IsValid:   return FType::Of(EKind::Bool);
		case ESwagBuiltin::Count:     return FType::Of(EKind::Int);
		case ESwagBuiltin::ToInt:     return FType::Of(EKind::Int);
		case ESwagBuiltin::ToFloat:   return FType::Of(EKind::Float);
		case ESwagBuiltin::ToString:  return FType::Of(EKind::String);
		case ESwagBuiltin::DeltaTime: return FType::Of(EKind::Float);
		case ESwagBuiltin::Round: case ESwagBuiltin::Floor: case ESwagBuiltin::Ceil:
			return FType::Of(EKind::Int);
		case ESwagBuiltin::Sqrt:      return FType::Of(EKind::Float);
		case ESwagBuiltin::Abs: case ESwagBuiltin::Min: case ESwagBuiltin::Max: case ESwagBuiltin::Clamp:
			return NumberResult();
		case ESwagBuiltin::Pow:       return FType::Dyn(); // int ** int is an int, unless the power is negative
		case ESwagBuiltin::Lerp:
			if (!Args.IsEmpty() && Args[0].Is(EKind::Color)) return FType::Of(EKind::Color, false);
			return FType::Of(EKind::Float, false);
		case ESwagBuiltin::Copy:
		{
			FType T = Args.IsEmpty() ? FType::Dyn() : Args[0];
			T.bExact = false;
			return T;
		}
		case ESwagBuiltin::Rgb: case ESwagBuiltin::Hsv:
			return FType::Of(EKind::Color);
		case ESwagBuiltin::Has:       return FType::Of(EKind::Bool);
		case ESwagBuiltin::Keys: case ESwagBuiltin::Values:
		{
			if (Args.IsEmpty() || !Args[0].IsMap()) return FType::Dyn().ArrayOf();
			FType T = Which == ESwagBuiltin::Keys ? *Args[0].Key : *Args[0].Value;
			return T.ArrayOf();
		}
		default:
			return FType::Dyn();
		}
	}

	/** A variable meets a value: the first one decides its type ("can't change type" after that). */
	void AssignType(FType& Var, bool& bSet, const FType& Value, const FSwagSpan& Span, const FString& What)
	{
		if (!bSet)
		{
			bSet = true;
			Var = Value;
			Var.bNullable = Value.bNullable || Value.Is(FType::EKind::Null);
			Var.bExact = Var.IsPrimitive() && !Var.bNullable; // an int variable is always an int: every later store is checked
			return;
		}
		if (Var.Is(FType::EKind::Null) && !Value.Is(FType::EKind::Null) && !Value.IsDynamic())
		{
			Var = Value; // x is null, then x = 5: it was waiting for its type, and can still be null
			Var.bNullable = true;
			Var.bExact = false;
			return;
		}
		CheckFits(Var, Value, Span, What);
	}

	/** Can Value go where Slot is? Reports it if not. What names the slot: "'x'", "f()'s 'times'". */
	bool CheckFits(const FType& Slot, const FType& Value, const FSwagSpan& Span, const FString& What)
	{
		using EKind = FType::EKind;
		if (Slot.Kind == EKind::Dynamic || Value.Kind == EKind::Dynamic)
		{
			// Unknown: fine - unless they're arrays of different depth (int[] against an array of arrays)
			if (Slot.IsDynamic() || Value.IsDynamic() || Slot.Dims == Value.Dims) return true;
			Error(Span, FString::Printf(TEXT("%s is %s, so it can't hold %s"), *What, *Slot.Described(), *Value.Described()));
			return false;
		}
		if (Value.Is(EKind::Null))
		{
			if (Slot.CanBeNull()) return true;
			Error(Span, FString::Printf(TEXT("%s is %s, so it can't be null"), *What, *Slot.Described()));
			return false;
		}
		if (Slot.Is(EKind::Float) && Value.Is(EKind::Int)) return true; // an int is fine where a float goes (it becomes 1.0)
		if (Slot.SameShape(Value)) return true;

		FString Hint;
		if (Slot.Is(EKind::Int) && Value.Is(EKind::Float)) Hint = TEXT(" - turn it into one with round(), floor() or int()");
		else if (Slot.Is(EKind::String)) Hint = TEXT(" - turn it into text with string() or \"{x}\"");
		Error(Span, FString::Printf(TEXT("%s is %s, so it can't hold %s%s"), *What, *Slot.Described(), *Value.Described(), *Hint));
		return false;
	}

	/** Does storing Value where Slot is need an instruction to keep Slot's promise? */
	static bool NeedsCoerce(const FType& Slot, const FType& Value)
	{
		if (!Slot.bExact || Slot.bNullable || !Slot.IsPrimitive()) return false; // only exact slots promise anything
		if (Slot.Is(FType::EKind::Float) && Value.Is(FType::EKind::Int)) return true;
		return !(Value.bExact && !Value.bNullable && Value.SameShape(Slot));
	}

	/**
	 * Makes register Reg's value certainly Slot's type: an int becomes a float, and a value the compiler can't
	 * vouch for (from a device, a field, an untyped parameter) is checked when it runs.
	 */
	void Coerce(const FType& Slot, const FType& Value, int32 Reg, const FSwagSpan& Span, const FString& Name)
	{
		if (!NeedsCoerce(Slot, Value)) return;
		if (Slot.Is(FType::EKind::Float) && Value.Is(FType::EKind::Int) && Value.bExact && !Value.bNullable)
		{
			Emit(Span, ESwagOp::IntToFloat, Reg);
			return;
		}
		Emit(Span, ESwagOp::CheckType, Reg, static_cast<int32>(Slot.RuntimeType()), AddName(Name));
	}

	static ESwagBinary ToBinary(ESwagAssignOp Op)
	{
		switch (Op)
		{
		case ESwagAssignOp::Sub: return ESwagBinary::Sub;
		case ESwagAssignOp::Mul: return ESwagBinary::Mul;
		case ESwagAssignOp::Div: return ESwagBinary::Div;
		case ESwagAssignOp::Mod: return ESwagBinary::Mod;
		default:                 return ESwagBinary::Add;
		}
	}

	static const TCHAR* Symbol(ESwagBinary Op)
	{
		static const TCHAR* const Symbols[] = { TEXT("+"), TEXT("-"), TEXT("*"), TEXT("/"), TEXT("%"), TEXT("=="), TEXT("!="), TEXT("<"), TEXT("<="), TEXT(">"), TEXT(">=") };
		return Symbols[static_cast<int32>(Op)];
	}

	/** The type of L op R, reporting operators that can't work on what they're given (the VM's rules, ahead of time). */
	FType BinaryType(ESwagBinary Op, const FType& L, const FType& R, const FSwagSpan& Span)
	{
		using EKind = FType::EKind;
		if (Op == ESwagBinary::Eq || Op == ESwagBinary::Ne) return FType::Of(EKind::Bool);
		const bool bCompare = IsComparison(Op);
		if (Op == ESwagBinary::Add && (L.Is(EKind::String) || R.Is(EKind::String))) return FType::Of(EKind::String); // "n = " + n
		if (L.IsDynamic() || R.IsDynamic()) return bCompare ? FType::Of(EKind::Bool) : FType::Dyn();
		if (!L.IsNumber() || !R.IsNumber())
		{
			Error(Span, FString::Printf(TEXT("'%s' needs two numbers, but got %s and %s"), Symbol(Op), *L.ToString(), *R.ToString()));
			return bCompare ? FType::Of(EKind::Bool) : FType::Dyn();
		}
		if (bCompare) return FType::Of(EKind::Bool);
		const bool bExact = L.bExact && R.bExact && !L.bNullable && !R.bNullable;
		return FType::Of(L.Is(EKind::Int) && R.Is(EKind::Int) ? EKind::Int : EKind::Float, bExact);
	}

	/** The instruction for L op R: the unchecked one when both sides are certainly ints (or floats). */
	static ESwagOp ArithOp(ESwagBinary Op, const FType& L, const FType& R)
	{
		const bool bInts = L.ExactInt() && R.ExactInt();
		const bool bFloats = L.ExactFloat() && R.ExactFloat();
		switch (Op)
		{
		case ESwagBinary::Add: return bInts ? ESwagOp::AddII : bFloats ? ESwagOp::AddFF : ESwagOp::Add;
		case ESwagBinary::Sub: return bInts ? ESwagOp::SubII : bFloats ? ESwagOp::SubFF : ESwagOp::Sub;
		case ESwagBinary::Mul: return bInts ? ESwagOp::MulII : bFloats ? ESwagOp::MulFF : ESwagOp::Mul;
		default:               return ToOp(Op);
		}
	}

	/** Conditions (and `not`, `and`, `or`) need true or false. */
	void RequireBool(const FType& T, const FSwagSpan& Span, const TCHAR* Context = nullptr)
	{
		if (T.IsDynamic() || T.Is(FType::EKind::Bool)) return;
		const FString Start = Context ? FString::Printf(TEXT("'%s' needs true or false"), Context) : FString(TEXT("Conditions must be true or false"));
		if (T.IsNumber()) Error(Span, FString::Printf(TEXT("%s, but this is %s - compare it, like: x > 0"), *Start, *T.Described()));
		else if (T.Is(FType::EKind::Null)) Error(Span, FString::Printf(TEXT("%s, but this is null - to check for null use: x != null"), *Start));
		else Error(Span, FString::Printf(TEXT("%s, but this is %s"), *Start, *T.Described()));
	}

	/** Two values that could end up in the same place (? : branches, array items): they must agree. */
	FType Either(const FType& A, const FType& B, const FSwagSpan& Span, const TCHAR* What)
	{
		using EKind = FType::EKind;
		if (A.IsDynamic() || B.IsDynamic()) return FType::Dyn();
		if (A.Is(EKind::Null) || B.Is(EKind::Null))
		{
			FType T = A.Is(EKind::Null) ? B : A;
			T.bNullable = true;
			T.bExact = false;
			return T;
		}
		if (A.SameShape(B))
		{
			FType T = A;
			T.bNullable = A.bNullable || B.bNullable;
			T.bExact = A.bExact && B.bExact;
			return T;
		}
		FString Hint;
		if (A.IsNumber() && B.IsNumber()) Hint = TEXT(" - write whole numbers as 1.0 to make them floats");
		Error(Span, FString::Printf(TEXT("%s must be the same type, but this has %s and %s%s"), What, *A.ToString(), *B.ToString(), *Hint));
		return FType::Dyn();
	}

	static FString NoFieldMessage(const FSwagStructType& Type, FName Field)
	{
		TArray<FString> Fields;
		for (const FName& Name : Type.Fields) Fields.Add(Name.ToString());
		return FString::Printf(TEXT("%s has no field '%s'%s (its fields: %s)"),
			*Type.Name.ToString(), *Field.ToString(), *Swag::Suggest(Field.ToString(), Fields), *FString::Join(Fields, TEXT(", ")));
	}

	const TArray<FSwagExprPtr> NoArgs;
};
} // namespace

int32 Swag::FindBuiltin(FStringView Name)
{
	for (int32 i = 0; i < static_cast<int32>(ESwagBuiltin::Num); ++i)
	{
		if (Name.Equals(GBuiltins[i].Name, ESearchCase::IgnoreCase)) return i;
	}
	return INDEX_NONE;
}

const FSwagBuiltinInfo& Swag::GetBuiltin(int32 Index)
{
	return GBuiltins[Index];
}

FSwagTypeInfo Swag::Interface(const FSwagAst& Ast)
{
	FSwagTypeInfo Out;
	for (const FSwagStmtPtr& S : Ast.Statements)
	{
		if (S->Kind == ESwagStmt::Fn)
		{
			const FSwagFnStmt& Fn = SwagCast<FSwagFnStmt>(*S);
			if (Fn.Name.StartsWith(TEXT("_"))) continue;
			FSwagFunctionInfo& F = Out.Functions.AddDefaulted_GetRef();
			F.Name = FName(*Fn.Name);
			for (const FSwagParam& Param : Fn.Params)
			{
				if (Param.Default && F.RequiredParams == INDEX_NONE) F.RequiredParams = F.Params.Num();
				F.Params.Add(ParamInfo(Param));
			}
			F.ReturnType = Fn.ReturnType.IsVoid() ? FString() : Fn.ReturnType.IsUntyped() ? FString(TEXT("any")) : Fn.ReturnType.ToString();
			F.bAsync = Fn.bAsync;
		}
		else if (S->Kind == ESwagStmt::Event)
		{
			const FSwagEventStmt& E = SwagCast<FSwagEventStmt>(*S);
			FSwagEventInfo& Info = Out.Events.AddDefaulted_GetRef();
			Info.Name = FName(*E.Name);
			for (const FSwagParam& Param : E.Params) Info.Params.Add(ParamInfo(Param));
		}
	}
	return Out;
}

FSwagCompileResult Swag::Generate(const FSwagAst& Ast, const ISwagSchema& Schema, const ISwagFileSystem* Files, const FString& FilePath, const FSwagDialect& Dialect)
{
	FSwagCompileResult Result;
	TSharedRef<FSwagProgram> Program = FCodegen(Schema, Result.Diagnostics, Files, Dialect).Run(Ast, FilePath);
	Program->Interface = Interface(Ast);
	Result.Diagnostics.StableSort([](const FSwagDiagnostic& A, const FSwagDiagnostic& B)
	{
		return A.Span.Line != B.Span.Line ? A.Span.Line < B.Span.Line : A.Span.Col < B.Span.Col;
	});
	if (!Result.HasErrors()) Result.Program = Program;
	return Result;
}

FSwagCompileResult Swag::Compile(FStringView Source, const FSwagDialect& Dialect, const ISwagSchema& Schema, const ISwagFileSystem* Files, const FString& FilePath)
{
	TArray<FSwagDiagnostic> SyntaxErrors;
	const FSwagAst Ast = Parse(Source, Dialect, SyntaxErrors);
	if (!SyntaxErrors.IsEmpty())
	{
		FSwagCompileResult Result;
		SyntaxErrors.StableSort([](const FSwagDiagnostic& A, const FSwagDiagnostic& B)
		{
			return A.Span.Line != B.Span.Line ? A.Span.Line < B.Span.Line : A.Span.Col < B.Span.Col;
		});
		Result.Diagnostics = MoveTemp(SyntaxErrors);
		return Result;
	}
	return Generate(Ast, Schema, Files, FilePath, Dialect);
}

FString Swag::Suggest(const FString& Typed, const TArray<FString>& Candidates)
{
	return DidYouMean(Typed, Candidates);
}

FString Swag::Disassemble(const FSwagProgram& Program)
{
	static const TCHAR* const Names[] = {
		TEXT("LoadK"), TEXT("Move"), TEXT("GetGlobal"), TEXT("SetGlobal"), TEXT("Me"),
		TEXT("Add"), TEXT("Sub"), TEXT("Mul"), TEXT("Div"), TEXT("Mod"),
		TEXT("Eq"), TEXT("Ne"), TEXT("Lt"), TEXT("Le"), TEXT("Gt"), TEXT("Ge"),
		TEXT("Neg"), TEXT("Not"), TEXT("Concat"),
		TEXT("Jump"), TEXT("JumpIf"), TEXT("JumpIfNull"), TEXT("JumpIfNotNull"),
		TEXT("EqJump"), TEXT("NeJump"), TEXT("LtJump"), TEXT("LeJump"), TEXT("GtJump"), TEXT("GeJump"),
		TEXT("AddII"), TEXT("SubII"), TEXT("MulII"), TEXT("AddFF"), TEXT("SubFF"), TEXT("MulFF"),
		TEXT("EqJumpII"), TEXT("NeJumpII"), TEXT("LtJumpII"), TEXT("LeJumpII"), TEXT("GtJumpII"), TEXT("GeJumpII"),
		TEXT("IntToFloat"), TEXT("CheckType"),
		TEXT("Unwrap"), TEXT("ExpectArray"), TEXT("MakeArray"), TEXT("MakeMap"), TEXT("ForItem"), TEXT("ForPair"), TEXT("MakeStruct"), TEXT("JumpIfField"),
		TEXT("SetMember"), TEXT("Index"), TEXT("SetIndex"), TEXT("Len"), TEXT("AddInt"), TEXT("AddGlobalInt"),
		TEXT("Call"), TEXT("Return"), TEXT("CallMethod"), TEXT("CallBuiltin"), TEXT("AwaitEvent"), TEXT("EmitEvent"), TEXT("Halt"),
	};
	static_assert(sizeof(Names) / sizeof(Names[0]) == static_cast<size_t>(ESwagOp::Halt) + 1, "op names out of sync");

	FString Out;
	for (int32 Pc = 0; Pc < Program.Code.Num(); ++Pc)
	{
		for (const FSwagRegion& R : Program.Regions)
		{
			if (R.Entry == Pc) Out += FString::Printf(TEXT("%s:\n"), *R.Label);
		}
		const FSwagInstr& I = Program.Code[Pc];
		Out += FString::Printf(TEXT("%4d  %-12s %d, %d, %d   ; line %d\n"), Pc, Names[static_cast<int32>(I.Op)], I.A, I.B, I.C, I.Line);
	}
	return Out;
}
