#include "SwagFileSystem.h"

namespace
{
	bool IsDeviceName(const FString& Segment)
	{
		// Windows treats these as devices in any folder and with any extension ("nul.swag").
		int32 Dot = INDEX_NONE;
		const FString Base = (Segment.FindChar(TEXT('.'), Dot) ? Segment.Left(Dot) : Segment).ToUpper();
		if (Base == TEXT("CON") || Base == TEXT("PRN") || Base == TEXT("AUX") || Base == TEXT("NUL")) return true;
		return Base.Len() == 4 && (Base.StartsWith(TEXT("COM")) || Base.StartsWith(TEXT("LPT")))
			&& Base[3] >= TEXT('1') && Base[3] <= TEXT('9');
	}
}

bool SwagPath::Normalize(FStringView Path, FString& OutPath, FString* OutError)
{
	auto Fail = [OutError](FString Message)
	{
		if (OutError) *OutError = MoveTemp(Message);
		return false;
	};

	TArray<FString> Parts;
	FString Segment;
	auto Flush = [&]() -> bool
	{
		if (Segment.IsEmpty() || Segment == TEXT(".")) { Segment.Reset(); return true; }
		if (Segment == TEXT(".."))
		{
			if (Parts.IsEmpty()) return Fail(TEXT("That path goes above / (the top of the disk)"));
			Parts.Pop();
		}
		else
		{
			const TCHAR Last = Segment[Segment.Len() - 1];
			if (Last == TEXT('.') || Last == TEXT(' ')) return Fail(FString::Printf(TEXT("'%s' can't end with '%c'"), *Segment, Last));
			if (IsDeviceName(Segment)) return Fail(FString::Printf(TEXT("'%s' is a reserved name"), *Segment));
			if (Segment.Len() > 64) return Fail(TEXT("A file or folder name can be at most 64 characters"));
			Parts.Add(Segment);
		}
		Segment.Reset();
		return true;
	};

	for (const TCHAR C : Path)
	{
		if (C == TEXT('/'))
		{
			if (!Flush()) return false;
			continue;
		}
		if (C < 32 || C == TEXT('\\') || C == TEXT(':') || C == TEXT('*') || C == TEXT('?')
			|| C == TEXT('"') || C == TEXT('<') || C == TEXT('>') || C == TEXT('|'))
		{
			return Fail(C < 32 ? FString(TEXT("Paths can't contain control characters"))
				: C == TEXT('\\') ? FString(TEXT("Use / between folders, not \\"))
				: FString::Printf(TEXT("Paths can't contain '%c'"), C));
		}
		Segment.AppendChar(C);
	}
	if (!Flush()) return false;
	if (Parts.Num() > 16) return Fail(TEXT("Folders can be at most 16 deep"));

	OutPath = TEXT("/") + FString::Join(Parts, TEXT("/"));
	return true;
}
