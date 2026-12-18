#include "SwagTypes.h"

namespace
{
	struct FNamedColor
	{
		const TCHAR* Name;
		uint8 R, G, B;
	};

	// sRGB, as a color picker shows them. The whites are what warm (2700 K) and cool (6500 K) bulbs look like.
	// Order matters where two names share a color: the first is the one printed (gray, not grey).
	const FNamedColor GColors[] = {
		{ TEXT("black"), 0, 0, 0 },       { TEXT("white"), 255, 255, 255 },
		{ TEXT("gray"), 128, 128, 128 },  { TEXT("grey"), 128, 128, 128 },
		{ TEXT("red"), 255, 0, 0 },       { TEXT("orange"), 255, 128, 0 },
		{ TEXT("yellow"), 255, 255, 0 },  { TEXT("green"), 0, 255, 0 },
		{ TEXT("cyan"), 0, 255, 255 },    { TEXT("blue"), 0, 0, 255 },
		{ TEXT("purple"), 128, 0, 255 },  { TEXT("magenta"), 255, 0, 255 },
		{ TEXT("pink"), 255, 105, 180 },  { TEXT("brown"), 139, 69, 19 },
		{ TEXT("warmwhite"), 255, 197, 143 }, { TEXT("coolwhite"), 201, 226, 255 },
	};

	int32 HexDigit(TCHAR C)
	{
		if (C >= TEXT('0') && C <= TEXT('9')) return C - TEXT('0');
		if (C >= TEXT('a') && C <= TEXT('f')) return C - TEXT('a') + 10;
		if (C >= TEXT('A') && C <= TEXT('F')) return C - TEXT('A') + 10;
		return -1;
	}
}

bool SwagColor::FromName(FStringView Name, FSwagValue& Out)
{
	for (const FNamedColor& C : GColors)
	{
		if (Name.Equals(C.Name, ESearchCase::IgnoreCase))
		{
			Out = FSwagValue::MakeColor(C.R, C.G, C.B);
			return true;
		}
	}
	return false;
}

bool SwagColor::FromText(FStringView Text, FSwagValue& Out)
{
	if (FromName(Text, Out)) return true;
	if ((Text.Len() != 7 && Text.Len() != 9) || Text[0] != TEXT('#')) return false;
	uint8 Bytes[4] = { 0, 0, 0, 255 };
	for (int32 i = 0; i < (Text.Len() - 1) / 2; ++i)
	{
		const int32 High = HexDigit(Text[1 + 2 * i]);
		const int32 Low = HexDigit(Text[2 + 2 * i]);
		if (High < 0 || Low < 0) return false;
		Bytes[i] = static_cast<uint8>(High * 16 + Low);
	}
	Out = FSwagValue::MakeColor(Bytes[0], Bytes[1], Bytes[2], Bytes[3]);
	return true;
}

const TCHAR* SwagColor::NameOf(const FSwagValue& Color)
{
	if (Color.Type != FSwagValue::EType::Color || Color.ColorChannel(3) != 255) return nullptr;
	for (const FNamedColor& C : GColors)
	{
		if (C.R == Color.ColorChannel(0) && C.G == Color.ColorChannel(1) && C.B == Color.ColorChannel(2)) return C.Name;
	}
	return nullptr;
}

void SwagColor::Names(TArray<FString>& Out)
{
	for (const FNamedColor& C : GColors) Out.Add(C.Name);
}

// ---- names --------------------------------------------------------------------

namespace
{
	struct FNameTable
	{
		TArray<FName> Names;     // id -> name; 0 is None
		TMap<FName, uint32> Ids; // name -> id
		FNameTable() { Names.Add(NAME_None); }
	};

	FNameTable& Table()
	{
		static FNameTable Instance; // made on first use, so it's ready even for values built during static init
		return Instance;
	}
}

uint32 SwagNames::Intern(FName Name)
{
	if (Name.IsNone()) return 0;
	FNameTable& T = Table();
	if (const uint32* Found = T.Ids.Find(Name)) return *Found;
	const uint32 Id = static_cast<uint32>(T.Names.Add(Name));
	T.Ids.Add(Name, Id);
	return Id;
}

const FName& SwagNames::Get(uint32 Id)
{
	const FNameTable& T = Table();
	return T.Names.IsValidIndex(static_cast<int32>(Id)) ? T.Names[static_cast<int32>(Id)] : T.Names[0];
}

// ---- values -------------------------------------------------------------------

const FString& FSwagValue::GetString() const
{
	static const FString Empty;
	return Type == EType::String ? StrRep->Text : Empty;
}

const FName& FSwagValue::GetName() const
{
	return (Type == EType::Device && !IsHandle()) || Type == EType::Enum ? SwagNames::Get(NameIds[0]) : SwagNames::Get(0);
}

const FName& FSwagValue::GetOwner() const
{
	return SwagNames::Get(Type == EType::Enum ? NameIds[1] : 0);
}

bool FSwagValue::Equals(const FSwagValue& Other) const
{
	return EqualsDepth(Other, 0);
}

bool FSwagValue::EqualsDepth(const FSwagValue& Other, int32 Depth) const
{
	if (IsNumber() && Other.IsNumber())
	{
		return Type == EType::Int && Other.Type == EType::Int ? I == Other.I : AsDouble() == Other.AsDouble();
	}
	if (Type != Other.Type) return false;
	switch (Type)
	{
	case EType::Bool:   return B == Other.B;
	case EType::String: return StrRep == Other.StrRep || StrRep->Text.Equals(Other.StrRep->Text, ESearchCase::CaseSensitive);
	case EType::Device: return Aux == Other.Aux && (IsHandle() ? Bits == Other.Bits : NameIds[0] == Other.NameIds[0]); // names are interned: same id = same name
	case EType::Array:  return Array == Other.Array;
	case EType::Map:    return Array == Other.Array;
	case EType::Enum:   return NameIds[0] == Other.NameIds[0] && NameIds[1] == Other.NameIds[1];
	case EType::Color:  return I == Other.I;
	case EType::Struct:
	{
		if (Array == Other.Array) return true;
		if (!Array || !Other.Array || Array->Struct != Other.Array->Struct) return false;
		if (Depth > 16) return false; // a struct that contains itself: stop rather than loop forever
		for (int32 i = 0; i < Array->Items.Num(); ++i)
		{
			if (!Array->Items[i].EqualsDepth(Other.Array->Items[i], Depth + 1)) return false;
		}
		return true;
	}
	default:            return true; // null == null
	}
}

FString FSwagValue::ToString() const
{
	return ToStringDepth(0);
}

FString FSwagValue::ToStringDepth(int32 Depth) const
{
	switch (Type)
	{
	case EType::Bool:   return B ? TEXT("true") : TEXT("false");
	case EType::Int:    return FString::Printf(TEXT("%lld"), static_cast<long long>(I));
	case EType::Float:  return FString::SanitizeFloat(F);
	case EType::String: return StrRep->Text;
	case EType::Device: return IsHandle() ? SwagHandles::Describe(Bits) : GetName().ToString();
	case EType::Enum:   return GetOwner().ToString() + TEXT(".") + GetName().ToString();
	case EType::Color:
	{
		if (const TCHAR* Named = SwagColor::NameOf(*this)) return Named;
		const int32 R = ColorChannel(0), G = ColorChannel(1), Bl = ColorChannel(2), A = ColorChannel(3);
		return A == 255
			? FString::Printf(TEXT("rgb(%d, %d, %d)"), R, G, Bl)
			: FString::Printf(TEXT("rgb(%d, %d, %d, %d)"), R, G, Bl, A);
	}
	case EType::Map:
	{
		if (!Array || Array->Items.IsEmpty()) return TEXT("[:]");
		if (Depth > 3) return TEXT("[...]");
		FString Out = TEXT("[");
		for (int32 i = 0; i < SwagMap::Num(*Array); ++i)
		{
			if (i > 0) Out += TEXT(", ");
			const FSwagValue& Key = SwagMap::KeyAt(*Array, i);
			Out += Key.Type == EType::String ? TEXT("\"") + Key.ToStringDepth(Depth + 1) + TEXT("\"") : Key.ToStringDepth(Depth + 1);
			Out += TEXT(": ");
			Out += SwagMap::ValueAt(*Array, i).ToStringDepth(Depth + 1);
		}
		return Out + TEXT("]");
	}
	case EType::Array:
	{
		if (!Array) return TEXT("[]");
		if (Depth > 3) return TEXT("[...]");
		FString Out = TEXT("[");
		for (int32 i = 0; i < Array->Items.Num(); ++i)
		{
			if (i > 0) Out += TEXT(", ");
			Out += Array->Items[i].ToStringDepth(Depth + 1);
		}
		return Out + TEXT("]");
	}
	case EType::Struct:
	{
		if (!Array || !Array->Struct) return TEXT("null");
		const FString TypeLabel = Array->Struct->Name.ToString();
		if (Depth > 3) return TypeLabel + TEXT("(...)");
		FString Out = TypeLabel + TEXT("(");
		for (int32 i = 0; i < Array->Items.Num(); ++i)
		{
			if (i > 0) Out += TEXT(", ");
			Out += Array->Struct->Fields[i].ToString() + TEXT(": ") + Array->Items[i].ToStringDepth(Depth + 1); // Plant(name: fern, water: 1.0)
		}
		return Out + TEXT(")");
	}
	default:            return TEXT("null");
	}
}

const TCHAR* FSwagValue::TypeName() const
{
	switch (Type)
	{
	case EType::Bool:   return TEXT("bool");
	case EType::Int:    return TEXT("int");
	case EType::Float:  return TEXT("float");
	case EType::String: return TEXT("string");
	case EType::Device: return TEXT("device");
	case EType::Array:  return TEXT("array");
	case EType::Map:    return TEXT("map");
	case EType::Enum:   return TEXT("enum value");
	case EType::Struct: return TEXT("struct");
	case EType::Color:  return TEXT("color");
	default:            return TEXT("null");
	}
}

FString FSwagValue::Described() const
{
	switch (Type)
	{
	case EType::Null:  return TEXT("null");
	case EType::Int:   return TEXT("an int");
	case EType::Array: return TEXT("an array");
	case EType::Map:   return TEXT("a map");
	case EType::Enum:  return TEXT("an enum value");
	case EType::Struct:
	{
		const FString TypeLabel = Array && Array->Struct ? Array->Struct->Name.ToString() : FString(TEXT("struct"));
		const TCHAR First = TypeLabel.IsEmpty() ? TEXT('x') : FChar::ToLower(TypeLabel[0]);
		const bool bVowel = First == TEXT('a') || First == TEXT('e') || First == TEXT('i') || First == TEXT('o') || First == TEXT('u');
		return (bVowel ? TEXT("an ") : TEXT("a ")) + TypeLabel; // "a Plant", "an Apple"
	}
	default:           return FString(TEXT("a ")) + TypeName();
	}
}

// ---- maps --------------------------------------------------------------------------

namespace
{
	uint64 MixHash(uint64 X)
	{
		X ^= X >> 33; X *= 0xff51afd7ed558ccdULL; X ^= X >> 33; X *= 0xc4ceb9fe1a85ec53ULL; X ^= X >> 33;
		return X;
	}

	uint64 KeyHash(const FSwagValue& Key)
	{
		using EType = FSwagValue::EType;
		switch (Key.Type)
		{
		case EType::Int:    return MixHash(static_cast<uint64>(Key.I));
		case EType::Bool:   return Key.B ? 0x9e3779b97f4a7c15ULL : 0x7f4a7c159e3779b9ULL;
		case EType::Device: return Key.IsHandle() ? MixHash(Key.Bits ^ 0x6a09e667f3bcc909ULL) : MixHash(0xd1ceULL << 40 ^ Key.NameIds[0]);
		case EType::Enum:   return MixHash(static_cast<uint64>(Key.NameIds[1]) << 32 | Key.NameIds[0]);
		case EType::String:
		{
			uint64 H = 1469598103934665603ULL; // FNV-1a over the characters
			const FString& Text = Key.GetString();
			const TCHAR* Chars = *Text;
			for (int32 i = 0; i < Text.Len(); ++i) { H ^= static_cast<uint64>(Chars[i]); H *= 1099511628211ULL; }
			return H;
		}
		default:            return 0;
		}
	}

	/** Same key: same type (1 and true are different keys) and same value. */
	bool SameKey(const FSwagValue& A, const FSwagValue& B) { return A.Type == B.Type && A.Equals(B); }

	/** The slot holding Key's pair, or the empty slot where it would go. Slots must not be empty. */
	int32 Probe(const FSwagArray& Map, const FSwagValue& Key)
	{
		const int32 Mask = Map.Slots.Num() - 1;
		int32 S = static_cast<int32>(KeyHash(Key) & static_cast<uint64>(Mask));
		while (Map.Slots[S] != -1 && !SameKey(Map.Items[Map.Slots[S] * 2], Key)) S = (S + 1) & Mask;
		return S;
	}
}

bool SwagMap::IsKey(const FSwagValue& Key)
{
	using EType = FSwagValue::EType;
	return Key.Type == EType::String || Key.Type == EType::Int || Key.Type == EType::Bool || Key.Type == EType::Enum || Key.Type == EType::Device;
}

void SwagMap::Reindex(FSwagArray& Map)
{
	int32 Size = 8;
	while (Size < Num(Map) * 2) Size *= 2;
	Map.Slots.Reset();
	Map.Slots.SetNum(Size);
	for (int32& Slot : Map.Slots) Slot = -1;
	for (int32 Pair = 0; Pair < Num(Map); ++Pair) Map.Slots[Probe(Map, KeyAt(Map, Pair))] = Pair;
}

const FSwagValue* SwagMap::Find(const FSwagArray& Map, const FSwagValue& Key)
{
	if (Map.Slots.IsEmpty()) return nullptr;
	const int32 Pair = Map.Slots[Probe(Map, Key)];
	return Pair == -1 ? nullptr : &Map.Items[Pair * 2 + 1];
}

bool SwagMap::Set(FSwagArray& Map, const FSwagValue& Key, const FSwagValue& Value)
{
	if (Map.Slots.IsEmpty()) Reindex(Map);
	const int32 S = Probe(Map, Key);
	if (Map.Slots[S] != -1)
	{
		Map.Items[Map.Slots[S] * 2 + 1] = Value;
		return false;
	}
	Map.Items.Add(Key);
	Map.Items.Add(Value);
	if (Num(Map) * 2 > Map.Slots.Num()) Reindex(Map); // keep at most half full: probes stay short
	else Map.Slots[S] = Num(Map) - 1;
	return true;
}

bool SwagMap::Remove(FSwagArray& Map, const FSwagValue& Key)
{
	if (Map.Slots.IsEmpty()) return false;
	const int32 Pair = Map.Slots[Probe(Map, Key)];
	if (Pair == -1) return false;
	Map.Items.RemoveAt(Pair * 2, 2); // the rest keep their order...
	Reindex(Map);                    // ...and move down a place: rebuild the index
	return true;
}
