#include "SwagLexer.h"

namespace
{
const TMap<FString, ESwagTok>& Keywords()
{
	// Case-insensitive (FString keys). Several spellings map to one token: `and`/`&&`, `not`/`!`, `when`/`on`.
	static const TMap<FString, ESwagTok> Map = {
		{ TEXT("if"), ESwagTok::If },           { TEXT("else"), ESwagTok::Else },
		{ TEXT("while"), ESwagTok::While },     { TEXT("foreach"), ESwagTok::Foreach },
		{ TEXT("in"), ESwagTok::In },           { TEXT("return"), ESwagTok::Return },
		{ TEXT("true"), ESwagTok::True },       { TEXT("false"), ESwagTok::False },
		{ TEXT("null"), ESwagTok::Null },       { TEXT("me"), ESwagTok::Me },
		{ TEXT("this"), ESwagTok::Me }, // `this` and `me` are the same: the device running the program
		{ TEXT("and"), ESwagTok::And },         { TEXT("or"), ESwagTok::Or },
		{ TEXT("not"), ESwagTok::Bang },        { TEXT("is"), ESwagTok::Is },
		{ TEXT("are"), ESwagTok::Are },         { TEXT("then"), ESwagTok::Then },
		{ TEXT("do"), ESwagTok::Do },           { TEXT("arg"), ESwagTok::Arg },  
		{ TEXT("when"), ESwagTok::When },       { TEXT("on"), ESwagTok::When },
		{ TEXT("await"), ESwagTok::Await },     { TEXT("enum"), ESwagTok::Enum },
		{ TEXT("async"), ESwagTok::Async },     { TEXT("as"), ESwagTok::As },
		{ TEXT("import"), ESwagTok::Import },   { TEXT("include"), ESwagTok::Include },
		{ TEXT("struct"), ESwagTok::Struct },   { TEXT("repeat"), ESwagTok::Repeat },
		{ TEXT("break"), ESwagTok::Break },     { TEXT("continue"), ESwagTok::Continue },
		{ TEXT("fn"), ESwagTok::Fn },           { TEXT("function"), ESwagTok::Fn },
		{ TEXT("until"), ESwagTok::Until },     { TEXT("event"), ESwagTok::Event },
		{ TEXT("emit"), ESwagTok::Emit }
	};
	return Map;
}

/** A line break ends a statement only if the line could end one; otherwise the next line continues it. */
bool CanEndStatement(ESwagTok Kind)
{
	switch (Kind)
	{
	case ESwagTok::Ident:  case ESwagTok::Int:    case ESwagTok::Float:    case ESwagTok::String:
	case ESwagTok::True:   case ESwagTok::False:  case ESwagTok::Null:     case ESwagTok::Me:
	case ESwagTok::RParen: case ESwagTok::RBracket: case ESwagTok::RBrace:
	case ESwagTok::Return: case ESwagTok::Else:   case ESwagTok::Then:     case ESwagTok::Do:
	case ESwagTok::Break:  case ESwagTok::Continue:
	case ESwagTok::PlusPlus: case ESwagTok::MinusMinus:
		return true;
	default:
		return false;
	}
}

bool IsSpace(TCHAR C) { return C == TEXT(' ') || C == TEXT('\t') || C == TEXT('\r') || C == TEXT('\n'); }

class FLexer
{
public:
	FLexer(FStringView InSrc, TArray<FSwagDiagnostic>& InDiags, int32 FirstLine, int32 FirstCol)
		: Src(InSrc), N(InSrc.Len()), Diags(InDiags), Line(FirstLine), LineStart(1 - FirstCol) {}

	TArray<FSwagToken> Run()
	{
		Levels.Add({ 0, false });
		HandleLineStart();
		while (I < N)
		{
			const int32 Start = I;
			const TCHAR C = Src[I++];
			switch (C)
			{
			case TEXT('\n'):
				if (ParenDepth == 0 && EndsStatement()) Emit(ESwagTok::Newline, Start);
				++Line;
				LineStart = I;
				if (ParenDepth == 0) HandleLineStart();
				break;
			case TEXT(' '): case TEXT('\t'): case TEXT('\r'):
				break;
			case TEXT('('): ++ParenDepth; Emit(ESwagTok::LParen, Start); break;
			case TEXT(')'): ParenDepth = FMath::Max(0, ParenDepth - 1); Emit(ESwagTok::RParen, Start); break;
			case TEXT('['): ++ParenDepth; Emit(ESwagTok::LBracket, Start); break;
			case TEXT(']'): ParenDepth = FMath::Max(0, ParenDepth - 1); Emit(ESwagTok::RBracket, Start); break;
			case TEXT('{'):
				Emit(ESwagTok::LBrace, Start);
				Levels.Add({ -1, true }); // its column is set by the first line inside it
				break;
			case TEXT('}'):
				// Close any indented blocks still open inside the braces, then the braces themselves.
				while (Levels.Num() > 1 && !Levels.Last().bBrace)
				{
					Levels.Pop();
					Emit(ESwagTok::Dedent, Start, Start);
				}
				if (Levels.Num() > 1) Levels.Pop();
				Emit(ESwagTok::RBrace, Start);
				break;
			case TEXT(','): Emit(ESwagTok::Comma, Start); break;
			case TEXT('.'): Emit(ESwagTok::Dot, Start); break;
			case TEXT(';'): Emit(ESwagTok::Semicolon, Start); break;
			case TEXT(':'): Emit(ESwagTok::Colon, Start); break;
			case TEXT('+'): Emit(Match(TEXT('+')) ? ESwagTok::PlusPlus : Match(TEXT('=')) ? ESwagTok::PlusEq : ESwagTok::Plus, Start); break;
			case TEXT('-'): Emit(Match(TEXT('-')) ? ESwagTok::MinusMinus : Match(TEXT('=')) ? ESwagTok::MinusEq : ESwagTok::Minus, Start); break;
			case TEXT('*'): Emit(Match(TEXT('=')) ? ESwagTok::StarEq : ESwagTok::Star, Start); break;
			case TEXT('%'): Emit(Match(TEXT('=')) ? ESwagTok::PercentEq : ESwagTok::Percent, Start); break;
			case TEXT('/'):
				if (Match(TEXT('/'))) { while (I < N && Src[I] != TEXT('\n')) ++I; }
				else if (Match(TEXT('*'))) BlockComment(Start);
				else Emit(Match(TEXT('=')) ? ESwagTok::SlashEq : ESwagTok::Slash, Start);
				break;
			case TEXT('!'): Emit(Match(TEXT('=')) ? ESwagTok::BangEq : ESwagTok::Bang, Start); break;
			case TEXT('='): Emit(Match(TEXT('=')) ? ESwagTok::EqEq : ESwagTok::Eq, Start); break;
			case TEXT('<'): Emit(Match(TEXT('=')) ? ESwagTok::LtEq : ESwagTok::Lt, Start); break;
			case TEXT('>'): Emit(Match(TEXT('=')) ? ESwagTok::GtEq : ESwagTok::Gt, Start); break;
			case TEXT('?'): Emit(Match(TEXT('.')) ? ESwagTok::QuestionDot : Match(TEXT('?')) ? ESwagTok::QuestionQuestion : ESwagTok::Question, Start); break;
			case TEXT('&'):
				if (Match(TEXT('&'))) Emit(ESwagTok::And, Start);
				else Error(Start, TEXT("Use '&&' or 'and' for logical and"));
				break;
			case TEXT('|'):
				if (Match(TEXT('|'))) Emit(ESwagTok::Or, Start);
				else Error(Start, TEXT("Use '||' or 'or' for logical or"));
				break;
			case TEXT('"'):
				StringLiteral(Start);
				break;
			default:
				if (FChar::IsDigit(C)) NumberLiteral(Start);
				else if (FChar::IsAlpha(C) || C == TEXT('_')) Word(Start);
				else Error(Start, FString::Printf(TEXT("I don't recognize the character '%c'"), C));
			}
		}

		if (EndsStatement()) Emit(ESwagTok::Newline, I, I);
		for (int32 L = Levels.Num() - 1; L > 0; --L)
		{
			if (!Levels[L].bBrace) Emit(ESwagTok::Dedent, I, I);
		}
		Emit(ESwagTok::Eof, I, I);
		return MoveTemp(Out);
	}

private:
	struct FLevel
	{
		int32 Col;    // -1 = a brace block whose first line hasn't been seen yet
		bool bBrace;  // braces own their indentation; only `}` closes them
	};

	FStringView Src;
	int32 N;
	TArray<FSwagDiagnostic>& Diags;
	TArray<FSwagToken> Out;
	TArray<FLevel> Levels;
	int32 I = 0;
	int32 Line;
	int32 LineStart;
	int32 ParenDepth = 0;

	TCHAR Peek(int32 Ahead = 0) const { return I + Ahead < N ? Src[I + Ahead] : TCHAR(0); }

	bool Match(TCHAR C)
	{
		if (Peek() != C) return false;
		++I;
		return true;
	}

	FSwagSpan SpanOf(int32 Start, int32 End) const { return FSwagSpan{ Line, Start - LineStart + 1, End - Start }; }

	FSwagToken& Emit(ESwagTok Kind, int32 Start, int32 End = -1)
	{
		if (End < 0) End = I;
		FSwagToken& T = Out.AddDefaulted_GetRef();
		T.Kind = Kind;
		T.Span = SpanOf(Start, End);
		T.bSpaceBefore = Start == 0 || IsSpace(Src[Start - 1]);
		T.bSpaceAfter = End >= N || IsSpace(Src[End]);
		return T;
	}

	void Error(int32 Start, FString Message) { Diags.Add({ SpanOf(Start, FMath::Max(Start + 1, I)), MoveTemp(Message) }); }

	bool EndsStatement() const { return !Out.IsEmpty() && CanEndStatement(Out.Last().Kind); }

	/**
	 * Called at the start of every line outside ( ) and [ ]. Compares the line's indentation with the
	 * open blocks and emits Indent / Dedent. Blank lines, comment lines and continuation lines are ignored.
	 */
	void HandleLineStart()
	{
		int32 Col = 0;
		while (I < N && (Src[I] == TEXT(' ') || Src[I] == TEXT('\t')))
		{
			Col += Src[I] == TEXT('\t') ? 4 : 1;
			++I;
		}
		const TCHAR C = Peek();
		if (C == 0 || C == TEXT('\n') || C == TEXT('\r')) return;                           // blank line
		if (C == TEXT('/') && (Peek(1) == TEXT('/') || Peek(1) == TEXT('*'))) return;      // comment line

		if (Out.IsEmpty())
		{
			Levels[0].Col = Col; // the first code line sets the base indentation
			return;
		}
		const ESwagTok Last = Out.Last().Kind;
		if (Last != ESwagTok::Newline && Last != ESwagTok::Semicolon && Last != ESwagTok::LBrace) return; // continuation

		FLevel& Top = Levels.Last();
		if (Top.bBrace && Top.Col < 0)
		{
			Top.Col = Col;
			return;
		}
		if (Col > Top.Col)
		{
			Levels.Add({ Col, false });
			Emit(ESwagTok::Indent, I, I);
			return;
		}
		while (Levels.Num() > 1 && Col < Levels.Last().Col)
		{
			if (Levels.Last().bBrace)
			{
				if (C != TEXT('}')) Error(I, TEXT("This line is less indented than the { } block it's inside"));
				return;
			}
			Levels.Pop();
			Emit(ESwagTok::Dedent, I, I);
		}
		if (Col != Levels.Last().Col)
		{
			Error(I, TEXT("This line's indentation doesn't line up with any line above it"));
		}
	}

	void BlockComment(int32 Start)
	{
		while (I < N && !(Src[I] == TEXT('*') && Peek(1) == TEXT('/')))
		{
			if (Src[I] == TEXT('\n'))
			{
				++Line;
				LineStart = I + 1;
			}
			++I;
		}
		if (I >= N)
		{
			Error(Start, TEXT("This /* comment is never closed - add */"));
			return;
		}
		I += 2;
	}

	void StringLiteral(int32 Start)
	{
		FString Text;
		TArray<FSwagStringPart> Parts;
		while (I < N && Src[I] != TEXT('"') && Src[I] != TEXT('\n'))
		{
			TCHAR Ch = Src[I];
			if (Ch == TEXT('\\') && I + 1 < N)
			{
				const TCHAR Esc = Src[I + 1];
				Ch = Esc == TEXT('n') ? TEXT('\n') : Esc == TEXT('t') ? TEXT('\t') : Esc; // \" \\ \{ \} keep the character
				Text.AppendChar(Ch);
				I += 2;
				continue;
			}
			if (Ch == TEXT('{'))
			{
				Parts.Add({ false, MoveTemp(Text), FSwagSpan() });
				Text = FString();
				const int32 ExprStart = ++I;
				int32 Depth = 1;
				while (I < N && Src[I] != TEXT('\n') && Src[I] != TEXT('"'))
				{
					if (Src[I] == TEXT('{')) ++Depth;
					if (Src[I] == TEXT('}') && --Depth == 0) break;
					++I;
				}
				if (Peek() != TEXT('}'))
				{
					Error(ExprStart - 1, TEXT("This { inside the text is never closed - add }, or write \\{ for a plain brace"));
					break;
				}
				Parts.Add({ true, FString(Src.Mid(ExprStart, I - ExprStart)), SpanOf(ExprStart, I) });
				++I; // }
				continue;
			}
			Text.AppendChar(Ch);
			++I;
		}
		if (!Match(TEXT('"')))
		{
			Error(Start, TEXT("This text is missing its closing quote \""));
			return;
		}
		FSwagToken& T = Emit(ESwagTok::String, Start);
		if (Parts.IsEmpty())
		{
			T.Text = MoveTemp(Text);
		}
		else
		{
			Parts.Add({ false, MoveTemp(Text), FSwagSpan() });
			T.Parts = MoveTemp(Parts);
		}
	}

	void NumberLiteral(int32 Start)
	{
		while (FChar::IsDigit(Peek())) ++I;
		bool bFloat = false;
		if (Peek() == TEXT('.') && FChar::IsDigit(Peek(1)))
		{
			bFloat = true;
			++I;
			while (FChar::IsDigit(Peek())) ++I;
		}
		const FString Digits(Src.Mid(Start, I - Start));

		// Suffixes: 1.5f (float), and durations in seconds: 500ms, 2s, 30min, 1h
		double Scale = 0.0;
		if (FChar::IsAlpha(Peek()))
		{
			const int32 SuffixStart = I;
			while (FChar::IsAlpha(Peek())) ++I;
			const FString Suffix(Src.Mid(SuffixStart, I - SuffixStart));
			if (Suffix.Equals(TEXT("f"), ESearchCase::IgnoreCase))        Scale = 1.0;
			else if (Suffix.Equals(TEXT("ms"), ESearchCase::IgnoreCase))  Scale = 0.001;
			else if (Suffix.Equals(TEXT("s"), ESearchCase::IgnoreCase))   Scale = 1.0;
			else if (Suffix.Equals(TEXT("min"), ESearchCase::IgnoreCase)) Scale = 60.0;
			else if (Suffix.Equals(TEXT("h"), ESearchCase::IgnoreCase))   Scale = 3600.0;
			else Error(SuffixStart, FString::Printf(TEXT("Unknown number ending '%s' - use f, ms, s, min or h"), *Suffix));
		}

		if (bFloat || Scale > 0.0)
		{
			Emit(ESwagTok::Float, Start).Float = FCString::Atod(*Digits) * (Scale > 0.0 ? Scale : 1.0);
		}
		else
		{
			Emit(ESwagTok::Int, Start).Int = FCString::Atoi64(*Digits);
		}
	}

	void Word(int32 Start)
	{
		while (FChar::IsAlnum(Peek()) || Peek() == TEXT('_')) ++I;
		FString Text(Src.Mid(Start, I - Start));
		const ESwagTok* Keyword = Keywords().Find(Text);
		FSwagToken& T = Emit(Keyword ? *Keyword : ESwagTok::Ident, Start);
		T.Text = MoveTemp(Text);
	}
};
} // namespace

TArray<FSwagToken> SwagLexer::Lex(FStringView Source, TArray<FSwagDiagnostic>& OutDiagnostics, int32 FirstLine, int32 FirstCol)
{
	return FLexer(Source, OutDiagnostics, FirstLine, FirstCol).Run();
}

bool SwagLexer::IsIdentifier(FStringView Text)
{
	if (Text.IsEmpty() || !(FChar::IsAlpha(Text[0]) || Text[0] == TEXT('_'))) return false;
	for (const TCHAR C : Text)
	{
		if (!FChar::IsAlnum(C) && C != TEXT('_')) return false;
	}
	return !Keywords().Contains(FString(Text));
}
