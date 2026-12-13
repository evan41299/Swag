#include "SwagFileSystem.h"

#if !defined(SWAG_STANDALONE)
#include "HAL/FileManager.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Misc/DateTime.h"
#endif

void SwagFiles::SortEntries(TArray<FSwagFileInfo>& Entries)
{
	Entries.Sort([](const FSwagFileInfo& A, const FSwagFileInfo& B) { return A.bFolder != B.bFolder ? A.bFolder : A.Path < B.Path; });
}

#if !defined(SWAG_STANDALONE)

FSwagDiskFileSystem::FSwagDiskFileSystem(const FString& InRoot, int64 InMaxFileBytes)
	: Root(FPaths::ConvertRelativePathToFull(InRoot))
	, MaxFileBytes(InMaxFileBytes)
{
	FPaths::NormalizeDirectoryName(Root);
	IFileManager::Get().MakeDirectory(*Root, true);
}

bool FSwagDiskFileSystem::ToDisk(FStringView Path, FString& OutDisk, FString& OutError, FString* OutNormalized) const
{
	FString Normalized;
	if (!SwagPath::Normalize(Path, Normalized, &OutError)) return false;
	// The trash is the disk's own business: reading or writing into it would let a script dig deleted files
	// back out of its way, or bury live ones. (A Recycle Bin app will get its own calls.)
	if (FSwagFileChange::Covers(FString(TEXT("/")) + TrashFolder, Normalized))
	{
		OutError = TEXT("That's the disk's trash folder");
		return false;
	}
	OutDisk = Root + Normalized; // Normalized starts with '/'
	if (OutNormalized) *OutNormalized = MoveTemp(Normalized);
	return true;
}

bool FSwagDiskFileSystem::ToGame(FString RealPath, FString& OutPath) const
{
	RealPath = FPaths::ConvertRelativePathToFull(RealPath);
	FPaths::NormalizeFilename(RealPath);
	if (!RealPath.RemoveFromStart(Root) || RealPath.IsEmpty()) return false;
	if (FSwagFileChange::Covers(FString(TEXT("/")) + TrashFolder, RealPath) || RealPath.EndsWith(TEXT(".tmp"))) return false; // trash, unfinished saves
	OutPath = MoveTemp(RealPath); // "/lib/math.swag"
	return true;
}

bool FSwagDiskFileSystem::Read(FStringView Path, FString& OutText, FString& OutError) const
{
	FString Disk, Normalized;
	if (!ToDisk(Path, Disk, OutError, &Normalized)) return false;
	if (IFileManager::Get().FileSize(*Disk) > MaxFileBytes)
	{
		OutError = FString::Printf(TEXT("%s is too big to open"), *Normalized);
		return false;
	}
	if (!FFileHelper::LoadFileToString(OutText, *Disk))
	{
		OutError = FString::Printf(TEXT("There's no file %s"), *Normalized); // never show the real path
		return false;
	}
	return true;
}

bool FSwagDiskFileSystem::Write(FStringView Path, const FString& Text, FString& OutError)
{
	FString Disk, Normalized;
	if (!ToDisk(Path, Disk, OutError, &Normalized)) return false;
	if (Normalized == TEXT("/"))
	{
		OutError = TEXT("Give the file a name");
		return false;
	}
	if (static_cast<int64>(Text.Len()) * static_cast<int64>(sizeof(TCHAR)) > MaxFileBytes)
	{
		OutError = FString::Printf(TEXT("%s is too big to save"), *Normalized);
		return false;
	}
	// All-or-nothing: write a temporary file next to the real one, then swap it in with one rename.
	// A crash or power cut mid-save leaves the old file (or a stray .tmp, which List ignores), never half a file.
	const FString Temp = Disk + TEXT(".tmp");
	if (!FFileHelper::SaveStringToFile(Text, *Temp, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM)
		|| !IFileManager::Get().Move(*Disk, *Temp, /*Replace*/ true, /*EvenIfReadOnly*/ false, /*Attributes*/ false, /*bDoNotRetryOrError*/ true))
	{
		IFileManager::Get().Delete(*Temp, false, false, true);
		OutError = FString::Printf(TEXT("Couldn't save %s"), *Normalized);
		return false;
	}
	return true;
}

bool FSwagDiskFileSystem::Delete(FStringView Path, FString& OutError)
{
	FString Disk, Normalized;
	if (!ToDisk(Path, Disk, OutError, &Normalized)) return false;
	if (Normalized == TEXT("/"))
	{
		OutError = TEXT("Can't delete the whole disk");
		return false;
	}
	if (!FPaths::FileExists(Disk) && !IFileManager::Get().DirectoryExists(*Disk))
	{
		OutError = FString::Printf(TEXT("There's nothing called %s"), *Normalized);
		return false;
	}
	// Deleted files and folders go to the disk's trash folder (date-stamped), never straight off the drive,
	// so a script or a player that deletes the wrong thing can get it back. A folder goes in one piece.
	const FString Trashed = FString::Printf(TEXT("%s/%s/%s-%s"), *Root, TrashFolder,
		*FDateTime::Now().ToString(TEXT("%Y%m%d-%H%M%S")), *FPaths::GetCleanFilename(Disk));
	IFileManager::Get().MakeDirectory(*FPaths::GetPath(Trashed), true);
	if (!IFileManager::Get().Move(*Trashed, *Disk, true, false, false, true))
	{
		OutError = FString::Printf(TEXT("Couldn't delete %s"), *Normalized);
		return false;
	}
	return true;
}

bool FSwagDiskFileSystem::Exists(FStringView Path) const
{
	FString Disk, Ignored;
	return ToDisk(Path, Disk, Ignored) && FPaths::FileExists(Disk);
}

void FSwagDiskFileSystem::List(FStringView Dir, FStringView Extension, TArray<FString>& OutPaths) const
{
	FString Disk, Ignored;
	if (!ToDisk(Dir, Disk, Ignored)) return;

	TArray<FString> Found;
	IFileManager::Get().FindFilesRecursive(Found, *Disk, *(TEXT("*") + FString(Extension)), true, false);
	for (const FString& File : Found)
	{
		FString Path;
		if (ToGame(File, Path)) OutPaths.Add(MoveTemp(Path));
	}
	OutPaths.Sort();
}

// ---- folders -----------------------------------------------------------------

bool FSwagDiskFileSystem::MakeFolder(FStringView Path, FString& OutError)
{
	FString Disk, Normalized;
	if (!ToDisk(Path, Disk, OutError, &Normalized)) return false;
	if (FPaths::FileExists(Disk))
	{
		OutError = FString::Printf(TEXT("There's already a file called %s"), *Normalized);
		return false;
	}
	if (!IFileManager::Get().MakeDirectory(*Disk, /*Tree*/ true)) // true = make missing parents too; fine if it exists
	{
		OutError = FString::Printf(TEXT("Couldn't make %s"), *Normalized);
		return false;
	}
	return true;
}

bool FSwagDiskFileSystem::Move(FStringView From, FStringView To, FString& OutError)
{
	FString FromDisk, ToDiskPath, FromPath, ToPath;
	if (!ToDisk(From, FromDisk, OutError, &FromPath) || !ToDisk(To, ToDiskPath, OutError, &ToPath)) return false;

	IFileManager& Files = IFileManager::Get();
	const bool bFolder = Files.DirectoryExists(*FromDisk);
	if (FromPath == TEXT("/") || ToPath == TEXT("/"))
	{
		OutError = TEXT("Can't move the whole disk");
		return false;
	}
	if (!bFolder && !FPaths::FileExists(FromDisk))
	{
		OutError = FString::Printf(TEXT("There's nothing called %s"), *FromPath);
		return false;
	}
	if (bFolder && FSwagFileChange::Covers(FromPath, ToPath))
	{
		OutError = TEXT("Can't move a folder into itself");
		return false;
	}
	// Windows ignores case: renaming "lamp.swag" to "Lamp.swag" finds "Lamp.swag" already there (it's the
	// same file). Only a different name counts as taken.
	const bool bJustCase = FromPath.Equals(ToPath, ESearchCase::IgnoreCase);
	if (!bJustCase && (FPaths::FileExists(ToDiskPath) || Files.DirectoryExists(*ToDiskPath)))
	{
		OutError = FString::Printf(TEXT("%s already exists"), *ToPath);
		return false;
	}

	Files.MakeDirectory(*FPaths::GetPath(ToDiskPath), true);
	if (!Files.Move(*ToDiskPath, *FromDisk, /*Replace*/ false, false, false, /*bDoNotRetryOrError*/ true))
	{
		OutError = FString::Printf(TEXT("Couldn't move %s"), *FromPath);
		return false;
	}
	return true;
}

bool FSwagDiskFileSystem::Stat(FStringView Path, FSwagFileInfo& OutInfo) const
{
	FString Disk, Normalized, Error;
	if (!ToDisk(Path, Disk, Error, &Normalized)) return false;
	const FFileStatData Data = IFileManager::Get().GetStatData(*Disk);
	if (!Data.bIsValid) return false;
	OutInfo.Path = Normalized;
	OutInfo.bFolder = Data.bIsDirectory;
	OutInfo.Size = Data.bIsDirectory ? 0 : Data.FileSize;
	OutInfo.ModifiedUnix = Data.ModificationTime.ToUnixTimestamp();
	return true;
}

void FSwagDiskFileSystem::ListFolder(FStringView Dir, TArray<FSwagFileInfo>& OutEntries) const
{
	FString Disk, Error;
	if (!ToDisk(Dir, Disk, Error)) return;

	// LEARN: IterateDirectoryStat calls the lambda once per entry with its stat data already filled in -
	// one pass over the folder instead of a list followed by a size/date lookup per file.
	IFileManager::Get().IterateDirectoryStat(*Disk, [this, &OutEntries](const TCHAR* RealPath, const FFileStatData& Data)
	{
		FString Path;
		if (ToGame(RealPath, Path))
		{
			FSwagFileInfo& Info = OutEntries.AddDefaulted_GetRef();
			Info.Path = MoveTemp(Path);
			Info.bFolder = Data.bIsDirectory;
			Info.Size = Data.bIsDirectory ? 0 : Data.FileSize;
			Info.ModifiedUnix = Data.ModificationTime.ToUnixTimestamp();
		}
		return true; // keep going
	});
	SwagFiles::SortEntries(OutEntries);
}

void FSwagDiskFileSystem::ListFolders(FStringView Dir, TArray<FString>& OutPaths) const
{
	FString Disk, Error;
	if (!ToDisk(Dir, Disk, Error)) return;

	TArray<FString> Found;
	IFileManager::Get().FindFilesRecursive(Found, *Disk, TEXT("*"), /*Files*/ false, /*Directories*/ true);
	for (const FString& Folder : Found)
	{
		FString Path;
		if (ToGame(Folder, Path)) OutPaths.Add(MoveTemp(Path));
	}
	OutPaths.Sort();
}

#endif // !SWAG_STANDALONE
