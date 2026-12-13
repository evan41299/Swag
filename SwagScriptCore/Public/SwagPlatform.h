#pragma once

// LEARN: the one place SwagScriptCore picks its base types. In Unreal that's Core (TArray, FString, FName...).
// Anywhere else, define SWAG_STANDALONE and the same names come from Standalone/SwagStandalone.h, built on the
// standard library. Every core file includes this instead of CoreMinimal.h, so the core never cares which it is.
//
// Rule for both builds: the core uses only what SwagStandalone.h provides. Reaching for anything else from
// Unreal (FPaths, delegates, UObjects) belongs in SwagScript, not here.
#if defined(SWAG_STANDALONE)
	#include "Standalone/SwagStandalone.h"
#else
	#include "CoreMinimal.h"
#endif
