#pragma once

#include "SwagPlatform.h"
#include "SwagTypes.h"

enum class ESwagTok : uint8
{
	// Punctuation
	LParen, RParen, LBrace, RBrace, LBracket, RBracket, Comma, Dot, Semicolon, Colon, Question,
	// Layout: Newline ends a statement; Indent/Dedent open and close indented blocks
	Newline, Indent, Dedent,
	// Operators
	Plus, Minus, Star, Slash, Percent,
	PlusPlus, MinusMinus, PlusEq, MinusEq, StarEq, SlashEq, PercentEq,
	Bang, BangEq, Eq, EqEq, Lt, LtEq, Gt, GtEq, And, Or,
	QuestionDot, QuestionQuestion,
	// Values
	Ident, Int, Float, String, True, False, Null, Me,
	// Keywords
	If, Else, While, Repeat, Until, Break, Continue, Foreach, In, Return, Is, Are, Then, Do,
	Arg, When, Await, Enum, Async, Fn, Import, Include, As, Struct, Event, Emit,
	Eof
};

/** A piece of an interpolated string: "hi {name}!" -> "hi ", name, "!" */
struct FSwagStringPart
{
	bool bExpr = false;
	FString Text;    // literal text, or the source of the expression between { }
	FSwagSpan Span;  // where the expression starts (for its error messages)
};

struct FSwagToken
{
	ESwagTok Kind = ESwagTok::Eof;
	FSwagSpan Span;
	FString Text;                    // identifier name, or plain string literal text
	int64 Int = 0;
	double Float = 0.0;
	bool bSpaceBefore = false;       // whitespace or a line start precedes the token
	bool bSpaceAfter = false;        // whitespace or a line end follows it
	TArray<FSwagStringPart> Parts;   // interpolated strings only
};

namespace SwagLexer
{
	/**
	 * Source -> tokens. Never fails: problems become diagnostics and lexing continues.
	 * FirstLine/FirstCol position the source inside a bigger file (used for "{expr}" inside strings).
	 */
	SWAGSCRIPTCORE_API TArray<FSwagToken> Lex(FStringView Source, TArray<FSwagDiagnostic>& OutDiagnostics, int32 FirstLine = 1, int32 FirstCol = 1);

	/** True if Text is usable as a name in scripts: letters, digits and _, not starting with a digit, not a keyword. */
	SWAGSCRIPTCORE_API bool IsIdentifier(FStringView Text);
}
