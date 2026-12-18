#pragma once

#include "SwagPlatform.h"
#include "SwagTypes.h"

/**
 * Syntax tree. Both dialects produce the same nodes:
 *
 *   Foreach Target in GetAgentsInRadius 100        foreach (target in GetAgentsInRadius(100)) {
 *       Target.Damage 100                              Damage(target, 100);
 *                                                  }
 *
 * The parser builds it; the compiler, outline, tree dump and future tools (type checker, formatter) read it.
 */

enum class ESwagExpr : uint8
{
	Int, Float, String, Interp, Bool, Null, Me, Name,
	Unary, Binary, Logical, Ternary, Coalesce, Unwrap,
	Call, Method, Index, Array, Map
};

enum class ESwagStmt : uint8
{
	Expr, Var, Assign, Block, If, While, Repeat, Break, Continue, Foreach, Return, Await,
	Fn, When, Enum, Import, Struct, Event, Emit
};

enum class ESwagUnary : uint8 { Neg, Not };
enum class ESwagBinary : uint8 { Add, Sub, Mul, Div, Mod, Eq, Ne, Lt, Le, Gt, Ge };
enum class ESwagAssignOp : uint8 { Set, Add, Sub, Mul, Div, Mod };

/** A written type: int, float[], Plant, Lamp. The compiler turns it into a static type (FType in SwagCompiler.cpp). */
struct FSwagTypeRef
{
	FString Name;         // empty = no type written
	int32 ArrayDims = 0;  // int[] = 1
	TSharedPtr<FSwagTypeRef> Key, Value; // map<Key, Value>: Name is "map"

	bool IsSet() const { return !Name.IsEmpty(); }
	bool IsMap() const { return Key.IsValid(); }
	bool IsUntyped() const { return !IsSet() || Name.Equals(TEXT("auto"), ESearchCase::IgnoreCase) || Name.Equals(TEXT("var"), ESearchCase::IgnoreCase); }
	bool IsVoid() const { return ArrayDims == 0 && Name.Equals(TEXT("void"), ESearchCase::IgnoreCase); }
	FString ToString() const
	{
		FString Out = Name;
		if (IsMap()) Out += TEXT("<") + Key->ToString() + TEXT(", ") + Value->ToString() + TEXT(">");
		for (int32 i = 0; i < ArrayDims; ++i) Out += TEXT("[]");
		return Out;
	}
};

struct FSwagExpr
{
	const ESwagExpr Kind;
	const FSwagSpan Span;
	virtual ~FSwagExpr() = default;

protected:
	FSwagExpr(ESwagExpr InKind, FSwagSpan InSpan) : Kind(InKind), Span(InSpan) {}
};

struct FSwagStmt
{
	const ESwagStmt Kind;
	const FSwagSpan Span;
	virtual ~FSwagStmt() = default;

protected:
	FSwagStmt(ESwagStmt InKind, FSwagSpan InSpan) : Kind(InKind), Span(InSpan) {}
};

using FSwagExprPtr = TUniquePtr<FSwagExpr>;
using FSwagStmtPtr = TUniquePtr<FSwagStmt>;

/** Binds a node type to its Kind so SwagCast can verify downcasts (Unreal builds without RTTI). */
template <typename BaseT, auto KindV>
struct TSwagNode : BaseT
{
	static constexpr decltype(KindV) StaticKind = KindV;
	explicit TSwagNode(FSwagSpan InSpan) : BaseT(KindV, InSpan) {}
};

template <typename T, typename BaseT>
const T& SwagCast(const BaseT& Node)
{
	check(Node.Kind == T::StaticKind);
	return static_cast<const T&>(Node);
}

// ---- expressions: produce a value -------------------------------------------

struct FSwagIntExpr      : TSwagNode<FSwagExpr, ESwagExpr::Int>      { using TSwagNode::TSwagNode; int64 Value = 0; };
struct FSwagFloatExpr    : TSwagNode<FSwagExpr, ESwagExpr::Float>    { using TSwagNode::TSwagNode; double Value = 0.0; };
struct FSwagStringExpr   : TSwagNode<FSwagExpr, ESwagExpr::String>   { using TSwagNode::TSwagNode; FString Value; };
struct FSwagInterpExpr   : TSwagNode<FSwagExpr, ESwagExpr::Interp>   { using TSwagNode::TSwagNode; TArray<FSwagExprPtr> Parts; }; // "hi {name}"
struct FSwagBoolExpr     : TSwagNode<FSwagExpr, ESwagExpr::Bool>     { using TSwagNode::TSwagNode; bool Value = false; };
struct FSwagNullExpr     : TSwagNode<FSwagExpr, ESwagExpr::Null>     { using TSwagNode::TSwagNode; };
struct FSwagMeExpr       : TSwagNode<FSwagExpr, ESwagExpr::Me>       { using TSwagNode::TSwagNode; };
struct FSwagNameExpr     : TSwagNode<FSwagExpr, ESwagExpr::Name>     { using TSwagNode::TSwagNode; FString Name; };
struct FSwagUnaryExpr    : TSwagNode<FSwagExpr, ESwagExpr::Unary>    { using TSwagNode::TSwagNode; ESwagUnary Op = ESwagUnary::Neg; FSwagExprPtr Operand; };
struct FSwagBinaryExpr   : TSwagNode<FSwagExpr, ESwagExpr::Binary>   { using TSwagNode::TSwagNode; ESwagBinary Op = ESwagBinary::Add; FSwagExprPtr Left, Right; };
struct FSwagLogicalExpr  : TSwagNode<FSwagExpr, ESwagExpr::Logical>  { using TSwagNode::TSwagNode; bool bAnd = true; FSwagExprPtr Left, Right; };
struct FSwagTernaryExpr  : TSwagNode<FSwagExpr, ESwagExpr::Ternary>  { using TSwagNode::TSwagNode; FSwagExprPtr Cond, Then, Else; };
struct FSwagCoalesceExpr : TSwagNode<FSwagExpr, ESwagExpr::Coalesce> { using TSwagNode::TSwagNode; FSwagExprPtr Left, Right; };     // a ?? b
struct FSwagUnwrapExpr   : TSwagNode<FSwagExpr, ESwagExpr::Unwrap>   { using TSwagNode::TSwagNode; FSwagExprPtr Operand; };         // a!
struct FSwagCallExpr     : TSwagNode<FSwagExpr, ESwagExpr::Call>     { using TSwagNode::TSwagNode; FString Callee; TArray<FSwagExprPtr> Args; };
struct FSwagIndexExpr    : TSwagNode<FSwagExpr, ESwagExpr::Index>    { using TSwagNode::TSwagNode; FSwagExprPtr Target, Index; };   // a[i]
struct FSwagArrayExpr    : TSwagNode<FSwagExpr, ESwagExpr::Array>    { using TSwagNode::TSwagNode; TArray<FSwagExprPtr> Items; };
struct FSwagMapExpr      : TSwagNode<FSwagExpr, ESwagExpr::Map>      { using TSwagNode::TSwagNode; TArray<FSwagExprPtr> Keys, Values; }; // ["gold": 10], [:]


/** target.Name args. Resolved by the compiler as a device call, an enum value, or dot-call sugar: Name(target, args). */
struct FSwagMethodExpr : TSwagNode<FSwagExpr, ESwagExpr::Method>
{
	using TSwagNode::TSwagNode;
	FSwagExprPtr Target;
	FString Method;
	TArray<FSwagExprPtr> Args;
	bool bSafe = false; // ?.
};

// ---- statements: do something ----------------------------------------------

struct FSwagBlockStmt  : TSwagNode<FSwagStmt, ESwagStmt::Block>  { using TSwagNode::TSwagNode; TArray<FSwagStmtPtr> Body; };
struct FSwagExprStmt   : TSwagNode<FSwagStmt, ESwagStmt::Expr>   { using TSwagNode::TSwagNode; FSwagExprPtr Expr; };
struct FSwagReturnStmt : TSwagNode<FSwagStmt, ESwagStmt::Return> { using TSwagNode::TSwagNode; FSwagExprPtr Value; }; // null = return nothing
struct FSwagWhileStmt  : TSwagNode<FSwagStmt, ESwagStmt::While>  { using TSwagNode::TSwagNode; FSwagExprPtr Cond; TUniquePtr<FSwagBlockStmt> Body; };

/** Typed declaration: int count / Lamp desk = find("desk lamp") */
struct FSwagVarStmt : TSwagNode<FSwagStmt, ESwagStmt::Var>
{
	using TSwagNode::TSwagNode;
	FSwagTypeRef Type;
	FString Name;
	FSwagExprPtr Init; // null = the type's default (0, 0.0 or null)
	/**
	 * `arg int brightness = 0`: a value the program can be given when it's run (`run lamptest 5`).
	 * Top level only, and Init must be a plain value - it's the default when nothing is given.
	 */
	bool bArg = false;
};

/** Name is value / Name = value (declares on first use), Colors are A, B, x += 1, x++, a[i] = v */
struct FSwagAssignStmt : TSwagNode<FSwagStmt, ESwagStmt::Assign>
{
	using TSwagNode::TSwagNode;
	FSwagExprPtr Target; // Name or Index
	ESwagAssignOp Op = ESwagAssignOp::Set;
	FSwagExprPtr Value;
	bool bExpectArray = false; // `X are Y` with a single Y: Y must already be an array
};

struct FSwagIfStmt : TSwagNode<FSwagStmt, ESwagStmt::If>
{
	using TSwagNode::TSwagNode;
	FSwagExprPtr Cond;                 // condition, or the value being bound
	TUniquePtr<FSwagBlockStmt> Then;
	FSwagStmtPtr Else;                 // Block or If
	// Bind-if-present: if Lamp l = find("desk") -> runs Then with l bound when the value isn't null
	bool bBind = false;
	FSwagTypeRef BindType;
	FString BindName;
};

struct FSwagForeachStmt : TSwagNode<FSwagStmt, ESwagStmt::Foreach>
{
	using TSwagNode::TSwagNode;
	FSwagTypeRef VarType;
	FString Var;
	FString ValueVar; // foreach k, v in stock (Var is the key) / foreach i, x in xs (Var is the index)
	FSwagExprPtr Items;
	TUniquePtr<FSwagBlockStmt> Body;
};

/** await door.opened */
struct FSwagAwaitStmt : TSwagNode<FSwagStmt, ESwagStmt::Await>
{
	using TSwagNode::TSwagNode;
	FSwagExprPtr Device; // null for the computer's own events (await tick)
	FString Event;
};

/** break / continue: leave the innermost loop, or skip to its next round. */
struct FSwagBreakStmt    : TSwagNode<FSwagStmt, ESwagStmt::Break>    { using TSwagNode::TSwagNode; };
struct FSwagContinueStmt : TSwagNode<FSwagStmt, ESwagStmt::Continue> { using TSwagNode::TSwagNode; };

struct FSwagRepeatStmt : TSwagNode<FSwagStmt, ESwagStmt::Repeat>
{
	using TSwagNode::TSwagNode;
	FSwagExprPtr Count;
	FSwagExprPtr Until;   // repeat until X: set instead of Count
	TUniquePtr<FSwagBlockStmt> Body;
};

struct FSwagParam
{
	FSwagTypeRef Type;
	FString Name;
	FSwagSpan Span;
	FSwagExprPtr Default; // must be a plain value: 3, "hi", true, null
};

/** void blink(int times) { ... } / auto greet(name) / fn greet(name) */
struct FSwagFnStmt : TSwagNode<FSwagStmt, ESwagStmt::Fn>
{
	using TSwagNode::TSwagNode;
	FSwagTypeRef ReturnType; // unset or auto = untyped (returns whatever it returns, null by default)
	FString Name;
	TArray<FSwagParam> Params;
	TUniquePtr<FSwagBlockStmt> Body;
	bool bAsync = false;
};

/** when lamp.toggled ... (also spelled `on`) / when me.hit(other) / when me.enter(Player p) */
struct FSwagWhenStmt : TSwagNode<FSwagStmt, ESwagStmt::When>
{
	using TSwagNode::TSwagNode;
	FString Device;      // empty for the computer's own events: when tick, on begin
	FString Event;
	FSwagSpan DeviceSpan;
	TArray<FSwagParam> Params; // the event's values it takes, in order (a device type filters: only Players)
	bool bParams = false;      // written with ( ), even empty
	TUniquePtr<FSwagBlockStmt> Body;
};

/** event opened(Entity by): something this script's device can announce, and the values that come with it. */
struct FSwagEventStmt : TSwagNode<FSwagStmt, ESwagStmt::Event>
{
	using TSwagNode::TSwagNode;
	FString Name;
	TArray<FSwagParam> Params;
};

/** emit opened(who): announce one of this script's events (only its own, so each event has one place it comes from). */
struct FSwagEmitStmt : TSwagNode<FSwagStmt, ESwagStmt::Emit>
{
	using TSwagNode::TSwagNode;
	FString Event;
	FSwagSpan EventSpan;
	TArray<FSwagExprPtr> Args;
};

/** enum Mode {Off, Low, High} */
struct FSwagEnumStmt : TSwagNode<FSwagStmt, ESwagStmt::Enum>
{
	using TSwagNode::TSwagNode;
	FString Name;
	TArray<FString> Members;
};

/** One field of a struct: [Type] name [= default] */
struct FSwagField
{
	FSwagTypeRef Type;     // unset or auto = untyped
	FString Name;
	FSwagExprPtr Default;  // null = 0 / 0.0 / false / [] / null, by type
	FSwagSpan Span;
};

/** struct Plant { string name; float water = 1.0 } */
struct FSwagStructStmt : TSwagNode<FSwagStmt, ESwagStmt::Struct>
{
	using TSwagNode::TSwagNode;
	FString Name;
	TArray<FSwagField> Fields;
};

/**
 * import lib.blink [as b]   -> Path "lib/blink", Alias "blink" (or "b"); names stay under the alias: blink.flash
 * include "lib/blink"       -> Path "lib/blink" (.swag optional), bInclude; names come in directly: flash
 */
struct FSwagImportStmt : TSwagNode<FSwagStmt, ESwagStmt::Import>
{
	using TSwagNode::TSwagNode;
	FString Path;
	FString Alias;
	bool bInclude = false;
};

struct FSwagAst
{
	TArray<FSwagStmtPtr> Statements;
};

/** Top-level declaration, for the outline / zoomed-out LOD. */
struct FSwagSymbol
{
	enum class EKind : uint8 { Variable, Arg, Function, Handler, Enum, Struct, Event };
	EKind Kind = EKind::Variable;
	FString Label; // "void blink(int times)", "arg int brightness", "when lamp.toggled", "event opened(Entity by)", "count"
	FSwagSpan Span;
};

namespace Swag
{
	/** Tokens -> tree. Always returns a tree; statements that failed to parse are left out. */
	SWAGSCRIPTCORE_API FSwagAst Parse(FStringView Source, const FSwagDialect& Dialect, TArray<FSwagDiagnostic>& OutDiagnostics);

	/** Indented text view of the tree (in-game "show tree" mode, debugging). */
	SWAGSCRIPTCORE_API FString DumpTree(const FSwagAst& Ast);

	SWAGSCRIPTCORE_API TArray<FSwagSymbol> Outline(const FSwagAst& Ast);
}
