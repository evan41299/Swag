#pragma once

#include "SwagPlatform.h"

/**
 * In-game paths look like "/scripts/blink.swag": '/' separated, rooted at the computer's disk.
 * Relative paths are taken from "/". They can never name anything outside the disk.
 */
namespace SwagPath
{
	/**
	 * Cleans up a path ("a//b/./c/../d" -> "/a/b/d"). False, with a reason, for anything that could
	 * escape the disk or confuse the real file system: ".." above "/", '\', ':', wildcards,
	 * control characters, names ending in '.' or ' ', and Windows device names like CON or NUL.
	 */
	SWAGSCRIPTCORE_API bool Normalize(FStringView Path, FString& OutPath, FString* OutError = nullptr);
}

/** One entry in a folder. */
struct FSwagFileInfo
{
	FString Path;           // in-game: "/lib/math.swag"
	bool bFolder = false;
	int64 Size = 0;         // bytes; 0 for folders
	int64 ModifiedUnix = 0; // seconds since 1970 (UTC). FDateTime::FromUnixTimestamp turns it into a date.
};

namespace SwagFiles
{
	/** Folders first, then files; each by name (case-insensitive, like FString's <). */
	SWAGSCRIPTCORE_API void SortEntries(TArray<FSwagFileInfo>& Entries);
}

/**
 * Something on a disk changed. File systems don't send these themselves (this module also builds outside
 * Unreal, without delegates); whoever owns the file system does - the OS sends one for every change.
 */
struct FSwagFileChange
{
	enum class EKind : uint8 { Written, Deleted, Moved, FolderMade, Mounted, Unmounted };

	EKind Kind = EKind::Written;
	FString Path;    // what changed (for Moved: where it was)
	FString NewPath; // Moved only: where it is now

	/** Is Path this file or folder, or inside it? ("/lib" covers "/lib/a.swag", not "/library.swag") */
	static bool Covers(const FString& Folder, const FString& Path)
	{
		return Path == Folder || Folder == TEXT("/") || Path.StartsWith(*(Folder + TEXT("/")));
	}
};

/**
 * Everything that reads or writes the computer's files goes through this: the editor, RunFile,
 * and later `import` and script file access. Backends: a sandboxed real folder (now), save games (later).
 *
 * Folders are real: they can be empty, and Delete and Move work on whole folders. The folder calls have
 * do-nothing defaults so a minimal file system (the tests' in-memory one) only needs the first five.
 */
class ISwagFileSystem
{
public:
	virtual ~ISwagFileSystem() = default;

	virtual bool Read(FStringView Path, FString& OutText, FString& OutError) const = 0;
	/** Creates the file, and any folders on the way to it. */
	virtual bool Write(FStringView Path, const FString& Text, FString& OutError) = 0;
	/** A file, or a whole folder with everything in it. */
	virtual bool Delete(FStringView Path, FString& OutError) = 0;
	/** Files only (a folder isn't "a file that exists"). Stat answers for both. */
	virtual bool Exists(FStringView Path) const = 0;

	/** Files under Dir (recursive) whose name ends in Extension (empty = all), as sorted in-game paths. */
	virtual void List(FStringView Dir, FStringView Extension, TArray<FString>& OutPaths) const = 0;

	// ---- folders -----------------------------------------------------------------------------------

	/** Makes the folder (and any missing parents). Fine if it's already there; an error if a file has that name. */
	virtual bool MakeFolder(FStringView Path, FString& OutError) { OutError = TEXT("This disk has no folders"); return false; }

	/** Moves or renames a file or a whole folder. To must not exist yet. Missing parents of To are made. */
	virtual bool Move(FStringView From, FStringView To, FString& OutError) { OutError = TEXT("This disk can't move files"); return false; }

	/** What's at Path (file or folder). False if nothing is. */
	virtual bool Stat(FStringView Path, FSwagFileInfo& OutInfo) const { return false; }

	/** What's directly inside Dir (not recursive): folders first, then files, each sorted by name. */
	virtual void ListFolder(FStringView Dir, TArray<FSwagFileInfo>& OutEntries) const {}

	/** Every folder under Dir (recursive), empty ones included, as sorted in-game paths. For tree views. */
	virtual void ListFolders(FStringView Dir, TArray<FString>& OutPaths) const {}
};

#if !defined(SWAG_STANDALONE) // built on Unreal's file APIs; a standalone build brings its own (std::filesystem)
/**
 * A real folder used as the disk. Paths are checked by SwagPath::Normalize before they touch it.
 * Saves are all-or-nothing (temp file + rename), and Delete moves files into the disk's ".trash" folder.
 */
class SWAGSCRIPTCORE_API FSwagDiskFileSystem final : public ISwagFileSystem
{
public:
	/** Root is created if missing. MaxFileBytes caps a single write (a runaway script can't fill the drive). */
	explicit FSwagDiskFileSystem(const FString& InRoot, int64 InMaxFileBytes = 1024 * 1024);

	virtual bool Read(FStringView Path, FString& OutText, FString& OutError) const override;
	virtual bool Write(FStringView Path, const FString& Text, FString& OutError) override;
	virtual bool Delete(FStringView Path, FString& OutError) override;
	virtual bool Exists(FStringView Path) const override;
	virtual void List(FStringView Dir, FStringView Extension, TArray<FString>& OutPaths) const override;
	virtual bool MakeFolder(FStringView Path, FString& OutError) override;
	virtual bool Move(FStringView From, FStringView To, FString& OutError) override;
	virtual bool Stat(FStringView Path, FSwagFileInfo& OutInfo) const override;
	virtual void ListFolder(FStringView Dir, TArray<FSwagFileInfo>& OutEntries) const override;
	virtual void ListFolders(FStringView Dir, TArray<FString>& OutPaths) const override;

	/** The real folder (for tooling and logs; never shown to scripts). */
	const FString& GetRoot() const { return Root; }

private:
	bool ToDisk(FStringView Path, FString& OutDisk, FString& OutError, FString* OutNormalized = nullptr) const;
	/** Real path under Root -> in-game path ("C:/.../Disk/lib/a.swag" -> "/lib/a.swag"). False if it's outside, trash or unfinished. */
	bool ToGame(FString RealPath, FString& OutPath) const;

	FString Root; // absolute, '/' separators, no trailing '/'
	int64 MaxFileBytes;
	static constexpr const TCHAR* TrashFolder = TEXT(".trash");
};
#endif
