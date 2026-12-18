#pragma once

#include "SwagPlatform.h"

struct FSwagSpan
{
	int32 Line = 0;
	int32 Col = 0;
	int32 Len = 0;
};

enum class ESwagSeverity : uint8 { Error, Warning };

struct FSwagDiagnostic
{
	FSwagSpan Span;
	FString Message;
	ESwagSeverity Severity = ESwagSeverity::Error;

	bool IsError() const { return Severity == ESwagSeverity::Error; }

	FString ToString() const
	{
		const TCHAR* Kind = IsError() ? TEXT("error") : TEXT("warning");
		return Span.Col > 0
			? FString::Printf(TEXT("%s line %d:%d  %s"), Kind, Span.Line, Span.Col, *Message)
			: FString::Printf(TEXT("%s line %d  %s"), Kind, Span.Line, *Message);
	}
};

/**
 * Per-player language options. Phase 1 accepts every spelling (low-symbol and C-style, freely mixed),
 * so this is empty. Switches go here as modes arrive (bCaseSensitive, bRequireTypes...).
 * Rule: only the lexer, parser and type checker may read these. Codegen and the VM never do,
 * so a mode can change which errors are reported but never what a program does.
 */
struct FSwagDialect
{
};

struct FSwagArray;

/** A struct's shape: its name and field names, in order. Owned by the compiled program. */
struct FSwagStructType
{
	FName Name;
	TArray<FName> Fields;

	int32 FieldIndex(FName Field) const
	{
		for (int32 i = 0; i < Fields.Num(); ++i) if (Fields[i] == Field) return i;
		return INDEX_NONE;
	}
};

/**
 * Names in values (devices, enums) as small numbers. Interned once, compared as integers, and the same in every
 * build (Unreal's FName is 8-12 bytes depending on the build; the standalone one is a whole string).
 * Game-thread only, like the rest of the VM.
 */
namespace SwagNames
{
	/** The id for Name (case-insensitive, like FName). 0 is NAME_None. */
	SWAGSCRIPTCORE_API uint32 Intern(FName Name);
	SWAGSCRIPTCORE_API const FName& Get(uint32 Id);
}

/** A string value's text, shared by every copy of the value and freed with the last one. */
struct FSwagString
{
	FString Text;
	int32 Refs = 1;
};

/**
 * Dynamically typed script value: 16 bytes, a tag and one 8-byte payload.
 *
 * LEARN: a tagged union. `Type` says which member of the union is live; reading any other is a bug. Before this,
 * every value carried a string and two names even when it held the number 3, and copying it (the VM does that on
 * every push and pop) built and freed all three. Now a copy is 16 bytes, plus a reference count for strings.
 * Strings are immutable and shared, so copying "hello" a million times is a million counter bumps, not copies.
 */
struct SWAGSCRIPTCORE_API FSwagValue
{
	enum class EType : uint8 { Null, Bool, Int, Float, String, Device, Array, Enum, Struct, Color, Map };

	EType Type = EType::Null;
	uint8 Aux = 0; // Device: 1 = a host handle in Bits (MakeHandle), 0 = a named device. Free padding: the value stays 16 bytes
	union
	{
		int64 I = 0;             // Int, or a Color packed as 0xRRGGBBAA (sRGB, like a color picker)
		bool B;                  // Bool
		double F;                // Float
		FSwagArray* Array;       // Array items, struct fields or a map's pairs. Lives on the runner's heap; reclaimed by its garbage collector
		FSwagString* StrRep;     // String (use GetString). Reference counted
		uint32 NameIds[2];       // Device: [0]; Enum: [0] member, [1] enum type (use GetName / GetOwner)
		uint64 Bits;             // all 8 bytes at once, for copying; a handle device's handle
	};

	FSwagValue() = default;
	// Copies are all 16 bytes at once (two moves): cheaper than field by field, and the padding is never read.
	FSwagValue(const FSwagValue& Other) { FMemory::Memcpy(static_cast<void*>(this), &Other, sizeof(FSwagValue)); if (Type == EType::String) ++StrRep->Refs; }
	FSwagValue(FSwagValue&& Other) noexcept { FMemory::Memcpy(static_cast<void*>(this), &Other, sizeof(FSwagValue)); Other.Type = EType::Null; }
	FSwagValue& operator=(const FSwagValue& Other)
	{
		if (Other.Type == EType::String) ++Other.StrRep->Refs; // first: Other may be this, or share our string
		Release();
		FMemory::Memcpy(static_cast<void*>(this), &Other, sizeof(FSwagValue));
		return *this;
	}
	FSwagValue& operator=(FSwagValue&& Other) noexcept
	{
		if (this != &Other)
		{
			Release();
			FMemory::Memcpy(static_cast<void*>(this), &Other, sizeof(FSwagValue));
			Other.Type = EType::Null;
		}
		return *this;
	}
	~FSwagValue() { Release(); }

	static FSwagValue MakeBool(bool V)                  { FSwagValue R; R.Type = EType::Bool;   R.B = V; return R; }
	static FSwagValue MakeInt(int64 V)                  { FSwagValue R; R.Type = EType::Int;    R.I = V; return R; }
	static FSwagValue MakeFloat(double V)               { FSwagValue R; R.Type = EType::Float;  R.F = V; return R; }
	static FSwagValue MakeString(FString V)             { FSwagValue R; R.Type = EType::String; R.StrRep = new FSwagString{ MoveTemp(V) }; return R; }
	static FSwagValue MakeDevice(FName Device)          { FSwagValue R; R.Type = EType::Device; R.NameIds[0] = SwagNames::Intern(Device); R.NameIds[1] = 0; return R; }
	/**
	 * A device the host knows by number, not by name: an entity, say. Swag never looks inside the number; the host
	 * answers calls on it (ISwagHost::CallHandle), says whether it still exists and how it prints.
	 */
	static FSwagValue MakeHandle(uint64 Handle)         { FSwagValue R; R.Type = EType::Device; R.Aux = 1; R.Bits = Handle; return R; }
	static FSwagValue MakeArray(FSwagArray* V)          { FSwagValue R; R.Type = EType::Array;  R.Array = V; return R; }
	static FSwagValue MakeEnum(FName Enum, FName Value) { FSwagValue R; R.Type = EType::Enum;   R.NameIds[0] = SwagNames::Intern(Value); R.NameIds[1] = SwagNames::Intern(Enum); return R; }
	static FSwagValue MakeStruct(FSwagArray* V)         { FSwagValue R; R.Type = EType::Struct; R.Array = V; return R; }
	static FSwagValue MakeMap(FSwagArray* V)            { FSwagValue R; R.Type = EType::Map;    R.Array = V; return R; }
	/** Arrays, structs and maps: values that live on a runner's heap (FSwagValue::Array). */
	bool IsHeap() const { return (Type == EType::Array || Type == EType::Struct || Type == EType::Map) && Array; }
	static FSwagValue MakeColor(uint8 Red, uint8 Green, uint8 Blue, uint8 Alpha = 255)
	{
		FSwagValue R;
		R.Type = EType::Color;
		R.I = (static_cast<int64>(Red) << 24) | (static_cast<int64>(Green) << 16) | (static_cast<int64>(Blue) << 8) | Alpha;
		return R;
	}

	/** Overwrite in place (the VM's fast paths): no temporary value, and a string being replaced is let go. */
	void SetInt(int64 V)    { Release(); Type = EType::Int;   I = V; }
	void SetFloat(double V) { Release(); Type = EType::Float; F = V; }
	void SetBool(bool V)    { Release(); Type = EType::Bool;  I = 0; B = V; }

	bool IsNull() const { return Type == EType::Null; }
	bool IsHandle() const { return Type == EType::Device && Aux == 1; }
	/** A handle device's number; 0 for anything else. */
	uint64 GetHandle() const { return IsHandle() ? Bits : 0; }
	bool IsNumber() const { return Type == EType::Int || Type == EType::Float; }
	double AsDouble() const { return Type == EType::Int ? static_cast<double>(I) : F; }
	/** A color's channel, 0 to 255: 0 red, 1 green, 2 blue, 3 alpha. */
	uint8 ColorChannel(int32 Index) const { return static_cast<uint8>((static_cast<uint64>(I) >> (24 - 8 * Index)) & 0xFF); }

	/** A string's text; empty for anything else. */
	const FString& GetString() const;
	/** A named device's name, or an enum value's member name; None for anything else (handle devices included). */
	const FName& GetName() const;
	/** An enum value's type name; None for anything else. */
	const FName& GetOwner() const;

	/** Values for primitives and enums, field by field for structs, identity for arrays, maps and devices. 1 == 1.0 is true. */
	bool Equals(const FSwagValue& Other) const;
	FString ToString() const;
	const TCHAR* TypeName() const;
	/** "an int", "a float", "null" - for error messages */
	FString Described() const;

private:
	void Release()
	{
		if (Type == EType::String && --StrRep->Refs == 0) delete StrRep;
	}
	FString ToStringDepth(int32 Depth) const;
	bool EqualsDepth(const FSwagValue& Other, int32 Depth) const;
};

static_assert(sizeof(FSwagValue) == 16, "FSwagValue should stay a 16-byte tag + payload");

/** How handle devices print (`print other`): the host's name for one while a runner works, else "#" and its number in hex. */
namespace SwagHandles
{
	SWAGSCRIPTCORE_API FString Describe(uint64 Handle);
}

/** Named colors (red, warmwhite...) and #rrggbb text. Shared by the compiler, printing and the Blueprint bridge. */
namespace SwagColor
{
	/** red, Warmwhite, grey: any case. False if it isn't a color name. */
	SWAGSCRIPTCORE_API bool FromName(FStringView Name, FSwagValue& Out);
	/** A color name, or #rrggbb / #rrggbbaa. */
	SWAGSCRIPTCORE_API bool FromText(FStringView Text, FSwagValue& Out);
	/** "red" for a color that has a name, else null. */
	SWAGSCRIPTCORE_API const TCHAR* NameOf(const FSwagValue& Color);
	SWAGSCRIPTCORE_API void Names(TArray<FString>& Out);
}

/**
 * Growable, reference-type array - or a struct's fields, when Struct is set - or a map, when bMap is set.
 * Owned by FSwagRunner's heap.
 *
 * LEARN: a map keeps its pairs in Items in the order they were added (key, value, key, value...), so
 * foreach visits them the same way on every machine (networking, replays), and Slots is a hash index
 * into them: open addressing, linear probing, a power-of-two size kept at least twice the pair count.
 */
struct FSwagArray
{
	TArray<FSwagValue> Items;
	const FSwagStructType* Struct = nullptr;
	const void* Owner = nullptr; // the runner whose heap it's on (values that cross to another runner are copied)
	bool bMarked = false;
	bool bMap = false;
	TArray<int32> Slots; // map only: pair index, or -1 for an empty slot
};

/** Maps: FSwagArrays with bMap set (FSwagValue::EType::Map). Used by the VM and by hosts building maps. */
namespace SwagMap
{
	/** Can this be a key? Text, whole numbers, true/false, enum values and devices (not floats, colors or collections). */
	SWAGSCRIPTCORE_API bool IsKey(const FSwagValue& Key);
	inline int32 Num(const FSwagArray& Map) { return Map.Items.Num() / 2; }
	inline const FSwagValue& KeyAt(const FSwagArray& Map, int32 Pair) { return Map.Items[Pair * 2]; }
	inline const FSwagValue& ValueAt(const FSwagArray& Map, int32 Pair) { return Map.Items[Pair * 2 + 1]; }
	/** Key's value, or nullptr when it isn't there. Key must be IsKey. */
	SWAGSCRIPTCORE_API const FSwagValue* Find(const FSwagArray& Map, const FSwagValue& Key);
	/** Sets Key's value, adding it at the end when it's new (returns true then). Key must be IsKey. */
	SWAGSCRIPTCORE_API bool Set(FSwagArray& Map, const FSwagValue& Key, const FSwagValue& Value);
	/** Removes Key; the rest keep their order. False if it wasn't there. */
	SWAGSCRIPTCORE_API bool Remove(FSwagArray& Map, const FSwagValue& Key);
	/** Rebuilds the index from Items (after copying or editing Items directly). */
	SWAGSCRIPTCORE_API void Reindex(FSwagArray& Map);
}
