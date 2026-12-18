#pragma once

#include "SwagPlatform.h"
#include "SwagTypes.h"
#include "SwagFileSystem.h"

struct FSwagAst;

/** One input of a function: a device's, or one a script offers other scripts. */
struct FSwagParamInfo
{
	FName Name;
	FString TypeName;                                  // "int", "float", "true/false", "text", "color", a device type ("Entity", "Door"), or "any"
	FSwagValue::EType Type = FSwagValue::EType::Null;  // what a typed word must become (SwagArgs::ParseWord); Null = any value
};

/** A function's shape: what to pass, what comes back, and what it does. */
struct FSwagFunctionInfo
{
	FName Name;
	TArray<FSwagParamInfo> Params;
	FString ReturnType; // empty = returns nothing; "any" = whatever it returns
	FString Tooltip;
	bool bAsync = false; // may wait: can't be called from another script (that call has to finish right away)
	int32 RequiredParams = INDEX_NONE; // the rest have defaults; INDEX_NONE = every parameter is needed
};

/** `event opened(Entity by)`: something a device can announce, and the values that come with it. */
struct FSwagEventInfo
{
	FName Name;
	TArray<FSwagParamInfo> Params;
};

/**
 * Everything one type of device offers: functions to call and events to listen to. A script is a type of device
 * (door.swag is Door): its functions, except _private ones, and the events it declares (Swag::Interface).
 */
struct FSwagTypeInfo
{
	TArray<FSwagFunctionInfo> Functions;
	TArray<FSwagEventInfo> Events;

	const FSwagFunctionInfo* FindFunction(FName Name) const { return Functions.FindByPredicate([&Name](const FSwagFunctionInfo& F) { return F.Name == Name; }); }
	const FSwagEventInfo* FindEvent(FName Name) const { return Events.FindByPredicate([&Name](const FSwagEventInfo& E) { return E.Name == Name; }); }
};

/**
 * The VM's instructions. Register-based: each function call gets a window of registers on its fiber's stack
 * (locals first, then temporaries), and instructions name their registers directly - `Add A B C` is
 * R[A] = R[B] + R[C], one instruction, where a stack machine needs four (push, push, add, store).
 *
 * R[x]   register x of the current call
 * RK(x)  x >= 0: register x; x < 0: constant -1 - x (so small literals cost no instruction to load)
 * K[x]   constant x
 */
enum class ESwagOp : uint8
{
	LoadK,             // R[A] = K[B]
	Move,              // R[A] = R[B]
	GetGlobal,         // R[A] = Globals[B]
	SetGlobal,         // Globals[A] = RK(B)
	Me,                // R[A] = me: who cast this program (a .spell file), else null

	Add, Sub, Mul, Div, Mod, // R[A] = RK(B) op RK(C)
	Eq, Ne, Lt, Le, Gt, Ge,  // R[A] = RK(B) op RK(C), true or false
	Neg, Not,          // R[A] = op RK(B)
	Concat,            // R[A] = the text of R[B] .. R[B+C-1], joined ("hi {name}")

	Jump,              // pc = A
	JumpIf,            // R[B] must be a bool; if it is C (0 false, 1 true): pc = A
	JumpIfNull,        // if R[B] is null: pc = A      (?. and if-bind)
	JumpIfNotNull,     // if R[B] isn't null: pc = A  (??)
	EqJump, NeJump, LtJump, LeJump, GtJump, GeJump, // if not (RK(B) op RK(C)): pc = A   (if, while, repeat on a comparison)

	// Unchecked: the compiler proved both sides are ints (II) or floats (FF), so no type tests at all.
	AddII, SubII, MulII,
	AddFF, SubFF, MulFF,
	EqJumpII, NeJumpII, LtJumpII, LeJumpII, GtJumpII, GeJumpII,
	IntToFloat,        // R[A] = R[A] as a float (1 -> 1.0), where a float is promised
	CheckType,         // R[A] must be of runtime type B (an int becomes a float if B is Float); Names[C] says what, for the error

	Unwrap,            // R[A] must not be null (a!)
	ExpectArray,       // R[A] must be an array (X are Y)
	MakeArray,         // R[A] = a new array of R[B] .. R[B+C-1]
	MakeMap,           // R[A] = a new map of C pairs: keys and values alternate in R[B] .. R[B+2C-1]
	ForItem,           // foreach x in c: R[A] = map R[B]'s key number R[C], or array R[B]'s item R[C]
	ForPair,           // foreach k, v in c: R[A], R[A+1] = map R[B]'s key and value number R[C], or array R[B]'s index R[C] and item
	MakeStruct,        // R[A] = a new Structs[B], its fields from R[C] on
	JumpIfField,       // R[B] is a struct with a field Names[C]: R[B] = that field, pc = A   (p.x when a function x also exists)
	SetMember,         // R[A].Names[B] = RK(C): a struct field, or the device's Set<Name>(value)
	Index,             // R[A] = R[B][RK(C)]          (a map without the key gives null)
	SetIndex,          // R[A][RK(B)] = RK(C)          (on a map, null removes the key)
	Len,               // R[A] = the length of array or map R[B] (foreach)
	AddInt,            // R[A] += B          (x++, x -= 2)
	AddGlobalInt,      // Globals[A] += B

	Call,              // R[B] .. R[B+C-1] are the arguments of Functions[A]; its result lands in R[B]
	Return,            // return RK(A) (from the top frame: the fiber ends)
	CallMethod,        // R[A] is a device (or a struct, for a field); R[A+1] .. R[A+C] the arguments; method Names[B]; result in R[A]
	CallBuiltin,       // R[A] .. R[A+C-1] the arguments of builtin B; result in R[A]
	AwaitEvent,        // pause until device R[B] emits Names[A] (B < 0: the computer's own event, await tick)
	EmitEvent,         // `emit Names[A](...)`: me announces it, with R[B] .. R[B+C-1] (ISwagHost::EmitEvent)
	Halt,
};

struct FSwagInstr
{
	ESwagOp Op;
	int32 A = 0;
	int32 B = 0;
	int32 C = 0;
	int32 Line = 0;
};

/** The computer's own events, which need no device: `on begin` (once, first frame) and `when tick` (every frame after). */
namespace SwagEvents
{
	inline const FName Begin(TEXT("begin"));
	inline const FName Tick(TEXT("tick"));
	/** FSwagHandler::Device for `when me.event`: matches the runner's `me` device at Emit time. */
	inline const FName MeDevice(TEXT("me"));
}

struct FSwagHandler
{
	FName Device; // NAME_None for SwagEvents; SwagEvents::MeDevice for `when me.event`
	FName Event;
	int32 Entry = 0;
	int32 FrameSize = 1; // registers it uses
	int32 Global = INDEX_NONE; // `when door.opened` with door a variable: Globals[Global] is the device, read when the event comes
	int32 Arity = 0;           // `when me.hit(other)`: the event's first Arity values go in registers 0..Arity-1
	TArray<FName> Filters;     // per parameter: a device type (`Player p`) the value must be for the handler to run; None = any
};

struct FSwagFunction
{
	FName Name;
	int32 Entry = INDEX_NONE;
	int32 Arity = 0;               // parameters in total
	int32 Required = 0;            // parameters without a default
	TArray<FSwagValue> Defaults;   // for parameters Required..Arity-1, filled in at the call site
	int32 FrameSize = 1;           // registers it uses: its parameters, locals and temporaries
	bool bExported = false;        // other scripts may call it (FSwagRunner::Call): the main file's, not _private
	bool bAsync = false;
};

/** Code range label for call stacks in runtime errors: "blink()", "when lamp.toggled". */
struct FSwagRegion
{
	int32 Entry = 0;
	FString Label;
};

/**
 * `arg int brightness = 0`: one value a program can be given when it's run (`run lamptest 5`, or by name:
 * `run lamptest brightness=5`). The runner puts it in Global before the first line runs.
 */
struct FSwagArgSpec
{
	FName Name;
	int32 Global = INDEX_NONE;
	FSwagValue Default;                              // what it is when it isn't given (null for a device arg)
	FSwagValue::EType Type = FSwagValue::EType::Null; // int, float, string, bool, color, or Device (`arg Door door`)
	FName TypeName;                                  // a device arg's type as written: "Door", "Entity"; None = any device
};

/** Immutable compiled script. Layout: main code, Halt, then each handler body, then each function. */
struct FSwagProgram
{
	TArray<FSwagInstr> Code;
	TArray<FSwagValue> Constants;
	TArray<FName> Names;
	TArray<FString> Globals;
	TArray<FSwagHandler> Handlers;
	TArray<FSwagArgSpec> Args;   // in the order they're written
	TArray<FSwagFunction> Functions;
	TArray<FSwagRegion> Regions; // sorted by Entry
	TArray<FSwagStructType> Structs;
	FSwagTypeInfo Interface;     // what it offers other scripts (Swag::Interface of its tree)
	int32 MainFrameSize = 1;     // registers the main (top-level) code uses

	/** The exported function called Name (case-insensitive), or INDEX_NONE. */
	int32 FindExport(FName Name) const
	{
		for (int32 i = 0; i < Functions.Num(); ++i) if (Functions[i].bExported && Functions[i].Name == Name) return i;
		return INDEX_NONE;
	}
};

struct FSwagCompileResult
{
	TSharedPtr<const FSwagProgram> Program; // null if there were errors (warnings don't block)
	TArray<FSwagDiagnostic> Diagnostics;    // errors and warnings, sorted by position

	bool HasErrors() const { return Diagnostics.ContainsByPredicate([](const FSwagDiagnostic& D) { return D.IsError(); }); }
};

/**
 * What the compiler may ask about the room. Implemented by the game (USwagScriptSubsystem).
 * Lets typos like `lamp.toggel` and wrong argument counts fail while typing instead of at runtime.
 */
class ISwagSchema
{
public:
	virtual ~ISwagSchema() = default;
	virtual bool HasDevice(FName Device) const = 0;
	virtual void DeviceNames(TArray<FName>& Out) const = 0;
	/** Number of arguments Device.Method takes, or INDEX_NONE if the device has no such function. */
	virtual int32 MethodArity(FName Device, FName Method) const = 0;
	virtual void MethodNames(FName Device, TArray<FName>& Out) const = 0;
	/** Device.Method's inputs and output, for completion and tools (the compiler doesn't need it). False if unknown. */
	virtual bool DescribeMethod(FName Device, FName Method, FSwagFunctionInfo& OutInfo) const { return false; }

	// ---- device types. All optional: a game that leaves them out keeps devices unchecked by type. ----

	/** What a device type offers (`arg Door door`, `Entity e`): functions and events. False if the game doesn't know Type. */
	virtual bool DescribeType(FName Type, FSwagTypeInfo& OutInfo) const { return false; }
	/** The type of a named device (world -> World), for checking `when world.playerJoined(n)`. None if it has none. */
	virtual FName DeviceType(FName Device) const { return NAME_None; }
	/** The type every program's `me` has (besides what the program itself declares). None = unknown. */
	virtual FName SelfType() const { return NAME_None; }
	/** True if DescribeType knows every device type there is: then an unknown type name is a mistake. */
	virtual bool HasClosedTypes() const { return false; }
};

/** Built-in functions. Any of them can also be called with a dot on its first argument: lights.count, lamp.isValid */
enum class ESwagBuiltin : uint8
{
	Print, Random, Wait, Assert, Find, IsValid, Add, Remove, Count, ToInt, ToFloat, ToString, DeltaTime,
	Abs, Min, Max, Clamp, Round, Floor, Ceil, Sqrt, Pow, Lerp, Copy,
	Rgb, Hsv,
	Has, Keys, Values,
	Num
};

struct FSwagBuiltinInfo
{
	const TCHAR* Name;
	int32 MinArgs;
	int32 MaxArgs; // -1 = any number
};

namespace Swag
{
	/** Source -> tokens -> tree -> bytecode. Name/scope errors are only checked once the syntax is valid. */
	/**
	 * Files: where `import` and `include` read libraries from (null = imports are an error).
	 * FilePath: the file being compiled ("/main.swag"), so imports can be found next to it.
	 */
	SWAGSCRIPTCORE_API FSwagCompileResult Compile(FStringView Source, const FSwagDialect& Dialect, const ISwagSchema& Schema,
		const ISwagFileSystem* Files = nullptr, const FString& FilePath = FString());

	/** Tree -> bytecode. Use when you already parsed (e.g. to share one parse with the outline view). */
	/** " - did you mean 'lamp'?" for the closest candidate, or empty. Used for messages at run time too. */
	SWAGSCRIPTCORE_API FString Suggest(const FString& Typed, const TArray<FString>& Candidates);

	SWAGSCRIPTCORE_API FSwagCompileResult Generate(const FSwagAst& Ast, const ISwagSchema& Schema,
		const ISwagFileSystem* Files = nullptr, const FString& FilePath = FString(), const FSwagDialect& Dialect = FSwagDialect());

	/** Index into the builtin table, or INDEX_NONE. Case-insensitive. */
	SWAGSCRIPTCORE_API int32 FindBuiltin(FStringView Name);
	SWAGSCRIPTCORE_API const FSwagBuiltinInfo& GetBuiltin(int32 Index);

	/**
	 * What a script offers other scripts, from its tree alone (no compiling, so two scripts can use each other):
	 * its top-level functions except _private ones, and the events it declares.
	 */
	SWAGSCRIPTCORE_API FSwagTypeInfo Interface(const FSwagAst& Ast);

	/** The program's instructions as text, one per line ("12  Add r2, r0, k3   ; line 4"). For tools and the curious. */
	SWAGSCRIPTCORE_API FString Disassemble(const FSwagProgram& Program);
}
