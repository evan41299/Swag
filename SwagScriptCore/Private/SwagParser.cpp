#include "SwagAst.h"
#include "SwagLexer.h"

namespace
{
enum class EPrec : uint8 { None, Ternary, Coalesce, Or, And, Equality, Comparison, Term, Factor, Unary, Postfix };

EPrec Next(EPrec P) { return static_cast<EPrec>(static_cast<uint8>(P) + 1); }

bool IsTypeKeyword(const FString& Word)
{
	static const TCHAR* const Types[] = { TEXT("int"), TEXT("float"), TEXT("bool"), TEXT("string"), TEXT("color"), TEXT("void"), TEXT("auto"), TEXT("var") };
	for (const TCHAR* Type : Types)
	{
		if (Word.Equals(Type, ESearchCase::IgnoreCase)) return true;
	}
	return false;
}

bool IsStatementEnd(ESwagTok Kind)
{
	switch (Kind)
	{
	case ESwagTok::Newline: case ESwagTok::Semicolon: case ESwagTok::Eof:
	case ESwagTok::RBrace:  case ESwagTok::Dedent:    case ESwagTok::Else:
		return true;
	default:
		return false;
	}
}

ESwagBinary ToBinary(ESwagTok Kind)
{
	switch (Kind)
	{
	case ESwagTok::Plus:    return ESwagBinary::Add;
	case ESwagTok::Minus:   return ESwagBinary::Sub;
	case ESwagTok::Star:    return ESwagBinary::Mul;
	case ESwagTok::Slash:   return ESwagBinary::Div;
	case ESwagTok::Percent: return ESwagBinary::Mod;
	case ESwagTok::EqEq:    return ESwagBinary::Eq;
	case ESwagTok::BangEq:  return ESwagBinary::Ne;
	case ESwagTok::Lt:      return ESwagBinary::Lt;
	case ESwagTok::LtEq:    return ESwagBinary::Le;
	case ESwagTok::Gt:      return ESwagBinary::Gt;
	default:                return ESwagBinary::Ge;
	}
}

/**
 * Recursive descent for statements, Pratt (precedence climbing) for expressions. Syntax only: no name lookup.
 *
 * Calls without parentheses: a name followed on the same line by something that can start an expression
 * is a call with that one argument (`Target.Damage 100`). The argument itself can't contain another
 * call without parentheses, so `Foo (Bar 1)` is needed for nesting.
 */
class FParser
{
public:
	FParser(TArray<FSwagToken>&& InTokens, TArray<FSwagDiagnostic>& InDiags)
		: Tokens(MoveTemp(InTokens)), Diags(InDiags) {}

	FSwagAst Run()
	{
		FSwagAst Ast;
		for (SkipTerminators(); !Check(ESwagTok::Eof); SkipTerminators())
		{
			if (Check(ESwagTok::RBrace))
			{
				ErrorAt(Advance(), TEXT("This '}' doesn't close anything"));
				bPanic = false;
				continue;
			}
			if (FSwagStmtPtr S = Statement()) Ast.Statements.Add(MoveTemp(S));
		}
		return Ast;
	}

	/** For "{expr}" inside strings. */
	FSwagExprPtr RunExpression()
	{
		FSwagExprPtr E = Expression();
		SkipTerminators();
		if (E && !Check(ESwagTok::Eof)) ErrorAt(Peek(), TEXT("Only one value fits inside { } in text"));
		return E;
	}

private:
	TArray<FSwagToken> Tokens;
	TArray<FSwagDiagnostic>& Diags;
	int32 Cur = 0;
	bool bPanic = false;
	bool bAllowCommand = true;   // may a bare name take an argument without parentheses here?
	bool bIsAssigns = false;     // at the start of a statement, `is` assigns instead of comparing

	// ---- tokens ------------------------------------------------------------

	const FSwagToken& Tok(int32 At) const { return Tokens[FMath::Min(At, Tokens.Num() - 1)]; }
	const FSwagToken& Peek(int32 Ahead = 0) const { return Tok(Cur + Ahead); }
	const FSwagToken& Prev() const { return Tok(FMath::Max(Cur - 1, 0)); }
	bool Check(ESwagTok Kind) const { return Peek().Kind == Kind; }

	const FSwagToken& Advance()
	{
		const FSwagToken& T = Tokens[Cur];
		if (T.Kind != ESwagTok::Eof) ++Cur;
		return T;
	}

	bool Match(ESwagTok Kind)
	{
		if (!Check(Kind)) return false;
		Advance();
		return true;
	}

	const FSwagToken& Expect(ESwagTok Kind, const TCHAR* Message)
	{
		if (Check(Kind)) return Advance();
		ErrorAt(Peek(), Message);
		return Peek();
	}

	void SkipTerminators() { while (Match(ESwagTok::Newline) || Match(ESwagTok::Semicolon)) {} }

	// ---- errors ------------------------------------------------------------

	void ErrorAt(const FSwagToken& T, FString Message)
	{
		if (bPanic) return; // one error per statement; avoids cascades
		bPanic = true;
		Diags.Add({ T.Span, MoveTemp(Message) });
	}

	void Synchronize()
	{
		bPanic = false;
		while (!Check(ESwagTok::Eof))
		{
			switch (Peek().Kind)
			{
			case ESwagTok::Newline: case ESwagTok::Semicolon:
				Advance();
				if (Check(ESwagTok::Indent)) SkipIndentedRegion(); // the broken statement's body
				return;
			case ESwagTok::RBrace:  case ESwagTok::Dedent:  case ESwagTok::Indent:
			case ESwagTok::If:      case ESwagTok::While:   case ESwagTok::Foreach: case ESwagTok::Return:
			case ESwagTok::Arg:     case ESwagTok::When:    case ESwagTok::Enum:    case ESwagTok::Fn:
			case ESwagTok::Await:   case ESwagTok::Event:   case ESwagTok::Emit:
				return;
			default:
				Advance();
			}
		}
	}

	void EndStatement()
	{
		if (Match(ESwagTok::Semicolon) || Match(ESwagTok::Newline)) return;
		if (IsStatementEnd(Peek().Kind)) return;
		ErrorAt(Peek(), TEXT("Expected the statement to end here (start a new line, or use ;)"));
	}

	// ---- declarations lookahead ---------------------------------------------

	static bool IsMapWord(const FString& Name) { return Name.Equals(TEXT("map"), ESearchCase::IgnoreCase); }

	/** Type := Ident ('<' Type ',' Type '>')? ('[' ']')*. Returns the index after it, or INDEX_NONE. bOutArray: an array or map type. */
	int32 ScanType(int32 At, bool& bOutArray) const
	{
		bOutArray = false;
		if (Tok(At).Kind != ESwagTok::Ident) return INDEX_NONE;
		if (IsMapWord(Tok(At).Text) && Tok(At + 1).Kind == ESwagTok::Lt)
		{
			bool bInner = false;
			At = ScanType(At + 2, bInner);
			if (At == INDEX_NONE || Tok(At).Kind != ESwagTok::Comma) return INDEX_NONE;
			At = ScanType(At + 1, bInner);
			if (At == INDEX_NONE || Tok(At).Kind != ESwagTok::Gt) return INDEX_NONE;
			bOutArray = true;
		}
		++At;
		while (Tok(At).Kind == ESwagTok::LBracket && !Tok(At).bSpaceBefore && Tok(At + 1).Kind == ESwagTok::RBracket)
		{
			At += 2;
			bOutArray = true;
		}
		return At;
	}

	enum class EDecl : uint8 { None, Variable, Function, Bind };

	/** What starts at At? `int x`, `Lamp l = ...` (Variable), `void f(...) <body>` (Function), or neither. */
	EDecl ScanDeclaration(int32 At) const
	{
		bool bArray = false;
		const int32 AfterType = ScanType(At, bArray);
		if (AfterType == INDEX_NONE || Tok(AfterType).Kind != ESwagTok::Ident) return EDecl::None;
		const FSwagToken& After = Tok(AfterType + 1);

		if (After.Kind == ESwagTok::LParen)
		{
			int32 Depth = 0;
			int32 P = AfterType + 1;
			for (; P < Tokens.Num(); ++P)
			{
				if (Tok(P).Kind == ESwagTok::LParen) ++Depth;
				else if (Tok(P).Kind == ESwagTok::RParen && --Depth == 0) break;
				else if (Tok(P).Kind == ESwagTok::Eof) return EDecl::None;
			}
			const ESwagTok BodyStart = Tok(P + 1).Kind;
			const bool bBody = BodyStart == ESwagTok::LBrace || BodyStart == ESwagTok::Do
				|| (BodyStart == ESwagTok::Newline && Tok(P + 2).Kind == ESwagTok::Indent);
			return bBody ? EDecl::Function : EDecl::None;
		}
		if (After.Kind == ESwagTok::Eq || After.Kind == ESwagTok::Is) return EDecl::Bind; // Type name = value
		if (IsStatementEnd(After.Kind) && (bArray || IsTypeKeyword(Tok(At).Text))) return EDecl::Variable;
		return EDecl::None;
	}

	FSwagTypeRef ParseType()
	{
		FSwagTypeRef Type;
		Type.Name = Expect(ESwagTok::Ident, TEXT("Expected a type name")).Text;
		if (IsMapWord(Type.Name) && Match(ESwagTok::Lt))
		{
			Type.Key = MakeShared<FSwagTypeRef>(ParseType());
			Expect(ESwagTok::Comma, TEXT("Expected ',' between the key and value types, like: map<string, int>"));
			Type.Value = MakeShared<FSwagTypeRef>(ParseType());
			Expect(ESwagTok::Gt, TEXT("Expected '>' to close the map type, like: map<string, int>"));
		}
		while (Check(ESwagTok::LBracket) && !Peek().bSpaceBefore && Peek(1).Kind == ESwagTok::RBracket)
		{
			Advance();
			Advance();
			++Type.ArrayDims;
		}
		return Type;
	}

	// ---- statements --------------------------------------------------------

	FSwagStmtPtr Statement()
	{
		FSwagStmtPtr S;
		switch (Peek().Kind)
		{
		case ESwagTok::If:      S = IfStatement(); break;
		case ESwagTok::While:   S = WhileStatement(); break;
		case ESwagTok::Repeat:  S = RepeatStatement(); break;
		case ESwagTok::Foreach: S = ForeachStatement(); break;
		case ESwagTok::Return:  S = ReturnStatement(); break;
		case ESwagTok::Break:    S = MakeUnique<FSwagBreakStmt>(Advance().Span);    EndStatement(); break;
		case ESwagTok::Continue: S = MakeUnique<FSwagContinueStmt>(Advance().Span); EndStatement(); break;
		case ESwagTok::Await:   S = AwaitStatement(); break;
		case ESwagTok::Arg:     S = ArgStatement(); break;
		case ESwagTok::When:    S = WhenStatement(); break;
		case ESwagTok::Enum:    S = EnumStatement(); break;
		case ESwagTok::Import:  S = ImportStatement(); break;
		case ESwagTok::Struct:  S = StructStatement(); break;
		case ESwagTok::Include: S = IncludeStatement(); break;
		case ESwagTok::Fn:      S = FunctionStatement(false); break;
		case ESwagTok::Event:   S = EventStatement(); break;
		case ESwagTok::Emit:    S = EmitStatement(); break;
		case ESwagTok::Async:
			Advance();
			if (Check(ESwagTok::Fn) || ScanDeclaration(Cur) == EDecl::Function) S = FunctionStatement(true);
			else ErrorAt(Peek(), TEXT("`async` goes before a function, like: async void fade()"));
			break;
		case ESwagTok::LBrace:  S = BraceBlock(); break;
		case ESwagTok::Indent:  UnexpectedIndent(); return nullptr;
		case ESwagTok::Ident:
		{
			const EDecl Decl = ScanDeclaration(Cur);
			if (Decl == EDecl::Function) S = FunctionStatement(false);
			else if (Decl == EDecl::Variable || Decl == EDecl::Bind) S = VarStatement();
			else S = ExpressionStatement();
			break;
		}
		default:                S = ExpressionStatement(); break;
		}
		if (bPanic)
		{
			Synchronize();
			return nullptr;
		}
		return S;
	}

	void UnexpectedIndent()
	{
		ErrorAt(Peek(), TEXT("This line is indented more than the one above it. Indent only after a line that starts a block (if, while, foreach, when...)"));
		SkipIndentedRegion();
		bPanic = false;
	}

	void SkipIndentedRegion()
	{
		int32 Depth = 0;
		do
		{
			if (Check(ESwagTok::Indent)) ++Depth;
			else if (Check(ESwagTok::Dedent)) --Depth;
			Advance();
		}
		while (Depth > 0 && !Check(ESwagTok::Eof));
	}

	/**
	 * A block after a header (if, foreach, spell...):
	 *   { ... }                      braces
	 *   <newline, indented lines>    indentation
	 *   then/do <statement>          one statement on the same line
	 *   <statement>                  only after a parenthesized condition: if (x) y
	 */
	TUniquePtr<FSwagBlockStmt> Body(bool bAllowBareStatement)
	{
		if (Check(ESwagTok::LBrace)) return BraceBlock();
		if (Check(ESwagTok::Then) || Check(ESwagTok::Do))
		{
			const FSwagToken& Word = Advance();
			if (Check(ESwagTok::Newline) && Peek(1).Kind == ESwagTok::Indent) return IndentedBlock();
			return InlineBlock(Word.Span);
		}
		if (Check(ESwagTok::Newline) && Peek(1).Kind == ESwagTok::Indent) return IndentedBlock();
		if (bAllowBareStatement && !IsStatementEnd(Peek().Kind)) return InlineBlock(Peek().Span);
		ErrorAt(Peek(), TEXT("Expected the body here: on the next lines, indented, or after `then` / `do`, or inside { }"));
		return nullptr;
	}

	TUniquePtr<FSwagBlockStmt> InlineBlock(FSwagSpan Span)
	{
		auto Node = MakeUnique<FSwagBlockStmt>(Span);
		if (FSwagStmtPtr S = Statement()) Node->Body.Add(MoveTemp(S));
		return Node;
	}

	TUniquePtr<FSwagBlockStmt> IndentedBlock()
	{
		Advance(); // newline
		auto Node = MakeUnique<FSwagBlockStmt>(Advance().Span); // indent
		for (SkipTerminators(); !Check(ESwagTok::Dedent) && !Check(ESwagTok::Eof); SkipTerminators())
		{
			if (FSwagStmtPtr S = Statement()) Node->Body.Add(MoveTemp(S));
		}
		Match(ESwagTok::Dedent);
		return Node;
	}

	TUniquePtr<FSwagBlockStmt> BraceBlock()
	{
		const FSwagToken& Open = Advance();
		auto Node = MakeUnique<FSwagBlockStmt>(Open.Span);
		for (SkipTerminators(); !Check(ESwagTok::RBrace) && !Check(ESwagTok::Eof); SkipTerminators())
		{
			if (Match(ESwagTok::Dedent)) continue; // stray layout token inside braces
			if (FSwagStmtPtr S = Statement()) Node->Body.Add(MoveTemp(S));
		}
		if (!Match(ESwagTok::RBrace)) ErrorAt(Open, TEXT("This '{' is never closed - add a '}'"));
		return Node;
	}

	/** `if (` / `while (` ... `)` lets a single statement follow directly: if (x) y */
	bool ClosedParenthesizedCondition(bool bStartedWithParen) const
	{
		return bStartedWithParen && Prev().Kind == ESwagTok::RParen;
	}

	FSwagStmtPtr IfStatement()
	{
		auto Node = MakeUnique<FSwagIfStmt>(Advance().Span);
		const bool bParen = Check(ESwagTok::LParen);
		if (ScanDeclaration(bParen ? Cur + 1 : Cur) == EDecl::Bind)
		{
			if (bParen) Advance();
			Node->bBind = true;
			Node->BindType = ParseType();
			Node->BindName = Expect(ESwagTok::Ident, TEXT("Expected a name to bind")).Text;
			Advance(); // = or is
			Node->Cond = Expression();
			if (bParen) Expect(ESwagTok::RParen, TEXT("Expected ')' to close the condition"));
		}
		else
		{
			Node->Cond = Expression();
		}
		if (bPanic) return nullptr;
		Node->Then = Body(ClosedParenthesizedCondition(bParen));

		const int32 Save = Cur; // else may sit on the next line
		while (Check(ESwagTok::Newline) || Check(ESwagTok::Semicolon)) Advance();
		if (!Match(ESwagTok::Else))
		{
			Cur = Save;
			return MoveTemp(Node);
		}
		if (Check(ESwagTok::If)) Node->Else = IfStatement();
		else Node->Else = Body(true);
		return MoveTemp(Node);
	}

	FSwagStmtPtr WhileStatement()
	{
		auto Node = MakeUnique<FSwagWhileStmt>(Advance().Span);
		const bool bParen = Check(ESwagTok::LParen);
		Node->Cond = Expression();
		if (bPanic) return nullptr;
		Node->Body = Body(ClosedParenthesizedCondition(bParen));
		return MoveTemp(Node);
	}

	FSwagStmtPtr RepeatStatement()
	{
		auto Node = MakeUnique<FSwagRepeatStmt>(Advance().Span);
		
		if (Match(ESwagTok::Until))
		{
			const bool bUntilParen = Check(ESwagTok::LParen);
			Node->Until = Expression();
			if (bPanic) return nullptr;
			Node->Body = Body(ClosedParenthesizedCondition(bUntilParen));
			return MoveTemp(Node);
		}
		
		const bool bParen = Check(ESwagTok::LParen);
		Node->Count = Expression();
		if (bPanic) return nullptr;
		Node->Body = Body(ClosedParenthesizedCondition(bParen));
		return MoveTemp(Node);
	}

	/** ["gold": 10, "wood": 3]: the first key has been read, and its ':'. */
	FSwagExprPtr MapLiteral(const FSwagSpan& Span, FSwagExprPtr FirstKey)
	{
		auto E = MakeUnique<FSwagMapExpr>(Span);
		E->Keys.Add(MoveTemp(FirstKey));
		E->Values.Add(NestedExpression());
		while (!bPanic && Match(ESwagTok::Comma))
		{
			E->Keys.Add(NestedExpression());
			Expect(ESwagTok::Colon, TEXT("Expected ':' after the key - every entry is key: value, like: [\"gold\": 10]"));
			E->Values.Add(NestedExpression());
		}
		Expect(ESwagTok::RBracket, TEXT("Expected ']' to close the map"));
		return MoveTemp(E);
	}

	FSwagStmtPtr ForeachStatement()
	{
		auto Node = MakeUnique<FSwagForeachStmt>(Advance().Span);
		// foreach (target in targets) / foreach target in targets / foreach (Agent a in agents) / foreach name, count in stock
		const bool bParen = Check(ESwagTok::LParen)
			&& (Peek(2).Kind == ESwagTok::In || Peek(3).Kind == ESwagTok::In || Peek(4).Kind == ESwagTok::In);
		if (bParen) Advance();
		bool bCompound = false;
		const int32 AfterType = ScanType(Cur, bCompound);
		if (AfterType != INDEX_NONE && Tok(AfterType).Kind == ESwagTok::Ident) Node->VarType = ParseType(); // foreach Agent a in agents
		Node->Var = Expect(ESwagTok::Ident, TEXT("Expected a name for each item, like: foreach light in lights")).Text;
		if (Match(ESwagTok::Comma))
		{
			Node->ValueVar = Expect(ESwagTok::Ident, TEXT("Expected a second name, like: foreach name, count in stock")).Text;
		}
		Expect(ESwagTok::In, TEXT("Expected `in`, like: foreach light in lights"));
		Node->Items = Expression();
		if (bParen) Expect(ESwagTok::RParen, TEXT("Expected ')' to close the foreach"));
		if (bPanic) return nullptr;
		Node->Body = Body(bParen);
		return MoveTemp(Node);
	}

	FSwagStmtPtr ReturnStatement()
	{
		auto Node = MakeUnique<FSwagReturnStmt>(Advance().Span);
		if (!IsStatementEnd(Peek().Kind)) Node->Value = Expression();
		EndStatement();
		return MoveTemp(Node);
	}

	FSwagStmtPtr AwaitStatement()
	{
		const FSwagToken& Word = Advance();
		auto Node = MakeUnique<FSwagAwaitStmt>(Word.Span);
		FSwagExprPtr Event = Expression();
		if (!Event) return nullptr;
		if (Event->Kind == ESwagExpr::Name) // await tick: the computer's own event
		{
			Node->Event = static_cast<FSwagNameExpr&>(*Event).Name;
			EndStatement();
			return MoveTemp(Node);
		}
		if (Event->Kind != ESwagExpr::Method || !static_cast<FSwagMethodExpr&>(*Event).Args.IsEmpty())
		{
			ErrorAt(Word, TEXT("await needs an event, like: await door.opened or await tick"));
			return nullptr;
		}
		FSwagMethodExpr& M = static_cast<FSwagMethodExpr&>(*Event);
		Node->Device = MoveTemp(M.Target);
		Node->Event = M.Method;
		EndStatement();
		return MoveTemp(Node);
	}

	/**
	 * arg int brightness = 0 / arg mode = "fast"
	 * A variable the program can be given when it's run. The type is optional (the default's type is used);
	 * the default isn't - a program always has a value to fall back on.
	 */
	FSwagStmtPtr ArgStatement()
	{
		Advance(); // arg
		bool bArray = false;
		FSwagTypeRef Type;
		const int32 AfterType = ScanType(Cur, bArray);
		if (AfterType != INDEX_NONE && Tok(AfterType).Kind == ESwagTok::Ident) Type = ParseType(); // a type, then the name
		const FSwagToken& Name = Expect(ESwagTok::Ident, TEXT("Expected the arg's name, like: arg int brightness = 0"));
		if (bPanic) return nullptr;

		auto Node = MakeUnique<FSwagVarStmt>(Name.Span);
		Node->Type = Type;
		Node->Name = Name.Text;
		Node->bArg = true;
		if (Match(ESwagTok::Eq) || Match(ESwagTok::Is)) Node->Init = Expression();
		else if (!Type.IsSet()) ErrorAt(Peek(), FString::Printf(TEXT("An arg needs a type or a default value, like: arg %s = 0, or arg int %s"), *Name.Text, *Name.Text));
		EndStatement();
		return MoveTemp(Node);
	}

	FSwagStmtPtr WhenStatement()
	{
		auto Node = MakeUnique<FSwagWhenStmt>(Advance().Span);
		if (Check(ESwagTok::Me)) // when me.hit: an event of whichever device runs this program (FSwagRunInputs::Me)
		{
			Node->DeviceSpan = Advance().Span;
			Node->Device = TEXT("me"); // SwagEvents::MeDevice (the parser doesn't depend on the compiler)
			Expect(ESwagTok::Dot, TEXT("Expected '.' and an event after 'me', like: when me.hit"));
			Node->Event = Expect(ESwagTok::Ident, TEXT("Expected an event name after '.'")).Text;
			if (bPanic) return nullptr;
			HandlerParams(*Node);
			if (bPanic) return nullptr;
			Node->Body = Body(false);
			return MoveTemp(Node);
		}
		const FSwagToken& First = Expect(ESwagTok::Ident, TEXT("Expected an event, like: when tick, on begin or when lamp.toggled"));
		Node->DeviceSpan = First.Span;
		if (Match(ESwagTok::Dot))
		{
			Node->Device = First.Text; // when lamp.toggled
			Node->Event = Expect(ESwagTok::Ident, TEXT("Expected an event name after '.'")).Text;
		}
		else
		{
			Node->Event = First.Text;  // when tick / on begin: the computer's own events
		}
		if (bPanic) return nullptr;
		HandlerParams(*Node);
		if (bPanic) return nullptr;
		Node->Body = Body(false);
		return MoveTemp(Node);
	}

	/** (other) / (Player p, contact) after a handler's event: the values it takes. */
	void HandlerParams(FSwagWhenStmt& Node)
	{
		if (!Match(ESwagTok::LParen)) return;
		Node.bParams = true;
		if (!Check(ESwagTok::RParen))
		{
			do { Node.Params.Add(Parameter()); } while (!bPanic && Match(ESwagTok::Comma));
		}
		Expect(ESwagTok::RParen, TEXT("Expected ')' after the event's values, like: when me.hit(other)"));
	}

	/** event opened(Entity by) / event reset() / event reset */
	FSwagStmtPtr EventStatement()
	{
		auto Node = MakeUnique<FSwagEventStmt>(Advance().Span);
		Node->Name = Expect(ESwagTok::Ident, TEXT("Expected the event's name, like: event opened(Entity by)")).Text;
		if (bPanic) return nullptr;
		if (Match(ESwagTok::LParen))
		{
			if (!Check(ESwagTok::RParen))
			{
				do { Node->Params.Add(Parameter()); } while (!bPanic && Match(ESwagTok::Comma));
			}
			Expect(ESwagTok::RParen, TEXT("Expected ')' after the event's values"));
			if (bPanic) return nullptr;
		}
		EndStatement();
		return MoveTemp(Node);
	}

	/** emit opened(who) / emit reset */
	FSwagStmtPtr EmitStatement()
	{
		auto Node = MakeUnique<FSwagEmitStmt>(Advance().Span);
		const FSwagToken& Name = Expect(ESwagTok::Ident, TEXT("Expected one of this script's events, like: emit opened(me)"));
		Node->Event = Name.Text;
		Node->EventSpan = Name.Span;
		if (bPanic) return nullptr;
		if (Match(ESwagTok::LParen))
		{
			if (!Check(ESwagTok::RParen))
			{
				do
				{
					FSwagExprPtr Arg = Expression();
					if (!Arg) return nullptr;
					Node->Args.Add(MoveTemp(Arg));
				} while (Match(ESwagTok::Comma));
			}
			Expect(ESwagTok::RParen, TEXT("Expected ')' after the event's values"));
			if (bPanic) return nullptr;
		}
		EndStatement();
		return MoveTemp(Node);
	}

	/**
	 * struct Plant { string name; float water = 1.0 }   or indented, one field per line.
	 * A field is: [Type] name [= default]
	 */
	FSwagStmtPtr StructStatement()
	{
		auto Node = MakeUnique<FSwagStructStmt>(Advance().Span);
		Node->Name = Expect(ESwagTok::Ident, TEXT("Expected the struct's name, like: struct Plant")).Text;
		if (bPanic) return nullptr;

		ESwagTok Close;
		if (Match(ESwagTok::LBrace)) Close = ESwagTok::RBrace;
		else if (Check(ESwagTok::Newline) && Peek(1).Kind == ESwagTok::Indent) { Advance(); Advance(); Close = ESwagTok::Dedent; }
		else
		{
			ErrorAt(Peek(), TEXT("Expected the fields, indented on the next lines or in { }, like: struct Point { int x; int y }"));
			return nullptr;
		}
		while (!Check(Close) && !Check(ESwagTok::Eof))
		{
			if (Match(ESwagTok::Comma) || Match(ESwagTok::Semicolon) || Match(ESwagTok::Newline)) continue;
			FSwagField Field;
			Field.Span = Peek().Span;
			bool bCompound = false;
			const int32 AfterType = ScanType(Cur, bCompound);
			if (AfterType != INDEX_NONE && Tok(AfterType).Kind == ESwagTok::Ident) Field.Type = ParseType(); // int x / int[] xs / map<string, int> stock
			Field.Name = Expect(ESwagTok::Ident, TEXT("Expected a field, like: int x or name")).Text;
			if (bPanic) return nullptr;
			if (Match(ESwagTok::Eq)) Field.Default = Expression();
			if (bPanic) return nullptr;
			if (!Check(Close) && !Check(ESwagTok::Newline) && !Check(ESwagTok::Semicolon) && !Check(ESwagTok::Comma))
			{
				ErrorAt(Peek(), TEXT("Expected the next field on a new line, or after ; or ,"));
				return nullptr;
			}
			Node->Fields.Add(MoveTemp(Field));
		}
		Expect(Close, Close == ESwagTok::RBrace ? TEXT("Expected } to close the struct") : TEXT("Expected the struct to end"));
		if (bPanic) return nullptr;
		if (Close == ESwagTok::RBrace) EndStatement();
		return MoveTemp(Node);
	}

	/** import lib.blink / import lib.blink as b */
	FSwagStmtPtr ImportStatement()
	{
		auto Node = MakeUnique<FSwagImportStmt>(Advance().Span);
		Node->Path = Expect(ESwagTok::Ident, TEXT("Expected a library name, like: import lib.blink")).Text;
		Node->Alias = Node->Path;
		while (!bPanic && Match(ESwagTok::Dot))
		{
			Node->Alias = Expect(ESwagTok::Ident, TEXT("Expected a name after '.', like: import lib.blink")).Text;
			Node->Path += TEXT("/") + Node->Alias;
		}
		if (!bPanic && Match(ESwagTok::As)) Node->Alias = Expect(ESwagTok::Ident, TEXT("Expected a short name after as, like: import lib.blink as b")).Text;
		if (bPanic) return nullptr;
		EndStatement();
		return MoveTemp(Node);
	}

	/** include "lib/blink" / include "lib/blink.swag" */
	FSwagStmtPtr IncludeStatement()
	{
		const FSwagToken& Word = Advance();
		auto Node = MakeUnique<FSwagImportStmt>(Word.Span);
		Node->bInclude = true;
		const FSwagToken& Path = Expect(ESwagTok::String, TEXT("Expected a file in quotes, like: include \"lib/blink\""));
		if (bPanic) return nullptr;
		if (!Path.Parts.IsEmpty())
		{
			ErrorAt(Path, TEXT("An include path can't use {..} - write the file name out"));
			return nullptr;
		}
		Node->Path = Path.Text;
		EndStatement();
		return MoveTemp(Node);
	}

	FSwagStmtPtr EnumStatement()
	{
		auto Node = MakeUnique<FSwagEnumStmt>(Advance().Span);
		Node->Name = Expect(ESwagTok::Ident, TEXT("Expected the enum's name, like: enum Mode {Off, Low, High}")).Text;
		if (bPanic) return nullptr;

		ESwagTok Close;
		if (Match(ESwagTok::LBrace)) Close = ESwagTok::RBrace;
		else if (Check(ESwagTok::Newline) && Peek(1).Kind == ESwagTok::Indent) { Advance(); Advance(); Close = ESwagTok::Dedent; }
		else
		{
			ErrorAt(Peek(), TEXT("Expected the values in { }, like: enum Mode {Off, Low, High}"));
			return nullptr;
		}
		while (!Check(Close) && !Check(ESwagTok::Eof))
		{
			if (Match(ESwagTok::Comma) || Match(ESwagTok::Newline) || Match(ESwagTok::Indent) || Match(ESwagTok::Dedent)) continue;
			Node->Members.Add(Expect(ESwagTok::Ident, TEXT("Expected a value name")).Text);
			if (bPanic) return nullptr;
		}
		Expect(Close, TEXT("This enum is never closed"));
		return MoveTemp(Node);
	}

	FSwagStmtPtr FunctionStatement(bool bAsync)
	{
		FSwagTypeRef ReturnType;
		const FSwagSpan Start = Peek().Span;
		if (!Match(ESwagTok::Fn)) ReturnType = ParseType();
		const FSwagToken& Name = Expect(ESwagTok::Ident, TEXT("Expected the function's name"));
		auto Node = MakeUnique<FSwagFnStmt>(Start);
		Node->Name = Name.Text;
		Node->ReturnType = ReturnType;
		Node->bAsync = bAsync;
		Expect(ESwagTok::LParen, TEXT("Expected '(' after the function name"));
		if (!bPanic && !Check(ESwagTok::RParen))
		{
			do { Node->Params.Add(Parameter()); } while (!bPanic && Match(ESwagTok::Comma));
		}
		Expect(ESwagTok::RParen, TEXT("Expected ')' after the parameters"));
		if (bPanic) return nullptr;
		Node->Body = Body(false);
		return MoveTemp(Node);
	}

	FSwagParam Parameter()
	{
		FSwagParam Param;
		bool bArray = false;
		const int32 AfterType = ScanType(Cur, bArray);
		if (AfterType != INDEX_NONE && Tok(AfterType).Kind == ESwagTok::Ident) Param.Type = ParseType();
		const FSwagToken& Name = Expect(ESwagTok::Ident, TEXT("Expected a parameter name"));
		Param.Name = Name.Text;
		Param.Span = Name.Span;
		if (Match(ESwagTok::Eq)) Param.Default = Expression();
		return Param;
	}

	/** int count / float speed = 2.5 / Lamp desk is find("desk lamp") */
	FSwagStmtPtr VarStatement()
	{
		FSwagTypeRef Type = ParseType();
		const FSwagToken& Name = Advance();
		auto Node = MakeUnique<FSwagVarStmt>(Name.Span);
		Node->Type = Type;
		Node->Name = Name.Text;
		if (Match(ESwagTok::Eq) || Match(ESwagTok::Is)) Node->Init = Expression();
		EndStatement();
		return MoveTemp(Node);
	}

	FSwagStmtPtr ExpressionStatement()
	{
		const FSwagSpan Start = Peek().Span;
		FSwagExprPtr Target;
		{
			TGuardValue<bool> AssignContext(bIsAssigns, true);
			Target = Expression();
		}
		if (!Target) return nullptr;

		ESwagAssignOp Op = ESwagAssignOp::Set;
		bool bAssign = true;
		bool bIncrement = false;
		switch (Peek().Kind)
		{
		case ESwagTok::Eq: case ESwagTok::Is: case ESwagTok::Are: Op = ESwagAssignOp::Set; break;
		case ESwagTok::PlusEq:    Op = ESwagAssignOp::Add; break;
		case ESwagTok::MinusEq:   Op = ESwagAssignOp::Sub; break;
		case ESwagTok::StarEq:    Op = ESwagAssignOp::Mul; break;
		case ESwagTok::SlashEq:   Op = ESwagAssignOp::Div; break;
		case ESwagTok::PercentEq: Op = ESwagAssignOp::Mod; break;
		case ESwagTok::PlusPlus:  Op = ESwagAssignOp::Add; bIncrement = true; break;
		case ESwagTok::MinusMinus: Op = ESwagAssignOp::Sub; bIncrement = true; break;
		default: bAssign = false;
		}

		if (!bAssign)
		{
			auto Node = MakeUnique<FSwagExprStmt>(Start);
			Node->Expr = MoveTemp(Target);
			EndStatement();
			return MoveTemp(Node);
		}

		const FSwagToken& OpTok = Advance();
		const bool bProperty = Target->Kind == ESwagExpr::Method
			&& SwagCast<FSwagMethodExpr>(*Target).Args.IsEmpty() && !SwagCast<FSwagMethodExpr>(*Target).bSafe;
		if (Target->Kind != ESwagExpr::Name && Target->Kind != ESwagExpr::Index && !bProperty)
		{
			ErrorAt(OpTok, TEXT("You can only assign to a variable, an array item or a device property, like: count is 3"));
			return nullptr;
		}
		auto Node = MakeUnique<FSwagAssignStmt>(Start);
		Node->Target = MoveTemp(Target);
		Node->Op = Op;
		if (bIncrement)
		{
			auto One = MakeUnique<FSwagIntExpr>(OpTok.Span);
			One->Value = 1;
			Node->Value = MoveTemp(One);
		}
		else if (OpTok.Kind == ESwagTok::Are)
		{
			// Colors are Red, Green, Blue -> an array. Targets are GetAgentsInRadius 100 -> must already be one.
			TArray<FSwagExprPtr> Items;
			do { Items.Add(Expression()); } while (!bPanic && Match(ESwagTok::Comma));
			if (Items.Num() == 1)
			{
				Node->Value = MoveTemp(Items[0]);
				Node->bExpectArray = true;
			}
			else
			{
				auto Array = MakeUnique<FSwagArrayExpr>(OpTok.Span);
				Array->Items = MoveTemp(Items);
				Node->Value = MoveTemp(Array);
			}
		}
		else
		{
			Node->Value = Expression();
		}
		EndStatement();
		return MoveTemp(Node);
	}

	// ---- expressions -------------------------------------------------------

	FSwagExprPtr Expression() { return ParsePrecedence(EPrec::Ternary); }

	/** Parentheses, brackets and argument lists start fresh: calls without () and comparisons with `is` work again. */
	FSwagExprPtr NestedExpression()
	{
		TGuardValue<bool> Commands(bAllowCommand, true);
		TGuardValue<bool> Assigns(bIsAssigns, false);
		return Expression();
	}

	FSwagExprPtr CommandArgument()
	{
		TGuardValue<bool> Commands(bAllowCommand, false);
		return Expression();
	}

	EPrec InfixPrec(const FSwagToken& T) const
	{
		switch (T.Kind)
		{
		case ESwagTok::Question:         return EPrec::Ternary;
		case ESwagTok::QuestionQuestion: return EPrec::Coalesce;
		case ESwagTok::Or:               return EPrec::Or;
		case ESwagTok::And:              return EPrec::And;
		case ESwagTok::Is:               return bIsAssigns ? EPrec::None : EPrec::Equality;
		case ESwagTok::EqEq: case ESwagTok::BangEq: return EPrec::Equality;
		case ESwagTok::Lt: case ESwagTok::LtEq: case ESwagTok::Gt: case ESwagTok::GtEq: return EPrec::Comparison;
		case ESwagTok::Plus: case ESwagTok::Minus: return EPrec::Term;
		case ESwagTok::Star: case ESwagTok::Slash: case ESwagTok::Percent: return EPrec::Factor;
		case ESwagTok::Dot: case ESwagTok::QuestionDot: return EPrec::Postfix;
		case ESwagTok::LBracket:         return T.bSpaceBefore ? EPrec::None : EPrec::Postfix; // a[i], not f [1]
		case ESwagTok::Bang:             return T.bSpaceBefore ? EPrec::None : EPrec::Postfix; // a!
		default:                         return EPrec::None;
		}
	}

	/** Can T start the argument of a call without parentheses? `f -1` yes, `f - 1` no; `f [1]` yes, `f[1]` no. */
	static bool StartsArgument(const FSwagToken& T)
	{
		switch (T.Kind)
		{
		case ESwagTok::Int: case ESwagTok::Float: case ESwagTok::String: case ESwagTok::Ident:
		case ESwagTok::True: case ESwagTok::False: case ESwagTok::Null: case ESwagTok::Me:
			return true;
		case ESwagTok::LBracket:
			return T.bSpaceBefore;
		case ESwagTok::Minus: case ESwagTok::Bang:
			return T.bSpaceBefore && !T.bSpaceAfter;
		default:
			return false;
		}
	}

	FSwagExprPtr ParsePrecedence(EPrec Min)
	{
		FSwagExprPtr Left = Prefix();
		while (Left && !bPanic)
		{
			const EPrec P = InfixPrec(Peek());
			if (P == EPrec::None || P < Min) break;
			Left = Infix(Advance(), MoveTemp(Left));
		}
		return Left;
	}

	FSwagExprPtr Prefix()
	{
		const FSwagToken& T = Peek();
		switch (T.Kind)
		{
		case ESwagTok::Int:
		{
			Advance();
			auto E = MakeUnique<FSwagIntExpr>(T.Span);
			E->Value = T.Int;
			return MoveTemp(E);
		}
		case ESwagTok::Float:
		{
			Advance();
			auto E = MakeUnique<FSwagFloatExpr>(T.Span);
			E->Value = T.Float;
			return MoveTemp(E);
		}
		case ESwagTok::String:
			Advance();
			return T.Parts.IsEmpty() ? StringLiteral(T.Span, T.Text) : Interpolation(T);
		case ESwagTok::True:
		case ESwagTok::False:
		{
			Advance();
			auto E = MakeUnique<FSwagBoolExpr>(T.Span);
			E->Value = T.Kind == ESwagTok::True;
			return MoveTemp(E);
		}
		case ESwagTok::Null: Advance(); return MakeUnique<FSwagNullExpr>(T.Span);
		case ESwagTok::Me:   Advance(); return MakeUnique<FSwagMeExpr>(T.Span);
		case ESwagTok::Minus:
		case ESwagTok::Bang:
		{
			Advance();
			auto E = MakeUnique<FSwagUnaryExpr>(T.Span);
			E->Op = T.Kind == ESwagTok::Minus ? ESwagUnary::Neg : ESwagUnary::Not;
			E->Operand = ParsePrecedence(EPrec::Unary);
			return MoveTemp(E);
		}
		case ESwagTok::LParen:
		{
			Advance();
			FSwagExprPtr Inner = NestedExpression();
			Expect(ESwagTok::RParen, TEXT("Expected ')' to close this group"));
			return Inner;
		}
		case ESwagTok::LBracket:
		{
			Advance();
			if (Check(ESwagTok::Colon) && Peek(1).Kind == ESwagTok::RBracket) // [:] an empty map
			{
				Advance();
				Advance();
				return MakeUnique<FSwagMapExpr>(T.Span);
			}
			auto E = MakeUnique<FSwagArrayExpr>(T.Span);
			if (!Check(ESwagTok::RBracket))
			{
				FSwagExprPtr First = NestedExpression();
				if (!bPanic && Match(ESwagTok::Colon)) return MapLiteral(T.Span, MoveTemp(First));
				E->Items.Add(MoveTemp(First));
				while (!bPanic && Match(ESwagTok::Comma)) E->Items.Add(NestedExpression());
			}
			Expect(ESwagTok::RBracket, TEXT("Expected ']' to close the list"));
			return MoveTemp(E);
		}
		case ESwagTok::Ident:
		{
			Advance();
			if (Check(ESwagTok::LParen) || (bAllowCommand && StartsArgument(Peek())))
			{
				auto E = MakeUnique<FSwagCallExpr>(T.Span);
				E->Callee = T.Text;
				E->Args = CallArguments();
				return MoveTemp(E);
			}
			auto E = MakeUnique<FSwagNameExpr>(T.Span);
			E->Name = T.Text;
			return MoveTemp(E);
		}
		default:
			ErrorAt(T, T.Kind == ESwagTok::Eof || T.Kind == ESwagTok::Newline
				? TEXT("The line ended where I expected a value")
				: TEXT("Expected a value here (a number, text, name or call)"));
			return nullptr;
		}
	}

	/** After a callee: `(a, b)`, or one argument without parentheses, or nothing. */
	TArray<FSwagExprPtr> CallArguments()
	{
		TArray<FSwagExprPtr> Args;
		if (Match(ESwagTok::LParen))
		{
			if (!Check(ESwagTok::RParen))
			{
				do { Args.Add(NestedExpression()); } while (!bPanic && Match(ESwagTok::Comma));
			}
			Expect(ESwagTok::RParen, TEXT("Expected ')' after the arguments"));
		}
		else if (bAllowCommand && StartsArgument(Peek()))
		{
			Args.Add(CommandArgument());
			if (Check(ESwagTok::Comma))
			{
				ErrorAt(Peek(), TEXT("Two or more arguments need parentheses, like: Damage(target, 100)"));
			}
		}
		return Args;
	}

	FSwagExprPtr StringLiteral(FSwagSpan Span, const FString& Text)
	{
		auto E = MakeUnique<FSwagStringExpr>(Span);
		E->Value = Text;
		return MoveTemp(E);
	}

	FSwagExprPtr Interpolation(const FSwagToken& T)
	{
		auto E = MakeUnique<FSwagInterpExpr>(T.Span);
		for (const FSwagStringPart& Part : T.Parts)
		{
			if (!Part.bExpr)
			{
				if (!Part.Text.IsEmpty()) E->Parts.Add(StringLiteral(T.Span, Part.Text));
				continue;
			}
			if (Part.Text.TrimStartAndEnd().IsEmpty())
			{
				ErrorAt(T, TEXT("Empty { } in text - put a value inside, like {name}"));
				return nullptr;
			}
			FParser Sub(SwagLexer::Lex(Part.Text, Diags, Part.Span.Line, Part.Span.Col), Diags);
			FSwagExprPtr Value = Sub.RunExpression();
			if (!Value) return nullptr;
			E->Parts.Add(MoveTemp(Value));
		}
		return MoveTemp(E);
	}

	FSwagExprPtr Infix(const FSwagToken& Op, FSwagExprPtr Left)
	{
		switch (Op.Kind)
		{
		case ESwagTok::Question:
		{
			auto E = MakeUnique<FSwagTernaryExpr>(Op.Span);
			E->Cond = MoveTemp(Left);
			E->Then = NestedExpression();
			Expect(ESwagTok::Colon, TEXT("Expected ':' between the two choices, like: x > 0 ? \"yes\" : \"no\""));
			E->Else = ParsePrecedence(EPrec::Ternary);
			return MoveTemp(E);
		}
		case ESwagTok::QuestionQuestion:
		{
			auto E = MakeUnique<FSwagCoalesceExpr>(Op.Span);
			E->Left = MoveTemp(Left);
			E->Right = ParsePrecedence(EPrec::Coalesce);
			return MoveTemp(E);
		}
		case ESwagTok::And:
		case ESwagTok::Or:
		{
			auto E = MakeUnique<FSwagLogicalExpr>(Op.Span);
			E->bAnd = Op.Kind == ESwagTok::And;
			E->Left = MoveTemp(Left);
			E->Right = ParsePrecedence(Next(InfixPrec(Op)));
			return MoveTemp(E);
		}
		case ESwagTok::Is:
		{
			auto E = MakeUnique<FSwagBinaryExpr>(Op.Span);
			E->Op = Match(ESwagTok::Bang) ? ESwagBinary::Ne : ESwagBinary::Eq; // `is not`
			E->Left = MoveTemp(Left);
			E->Right = ParsePrecedence(EPrec::Comparison);
			return MoveTemp(E);
		}
		case ESwagTok::Dot:
		case ESwagTok::QuestionDot:
		{
			const FSwagToken& Name = Expect(ESwagTok::Ident, TEXT("Expected a name after '.'"));
			auto E = MakeUnique<FSwagMethodExpr>(Name.Span);
			E->Target = MoveTemp(Left);
			E->Method = Name.Text;
			E->bSafe = Op.Kind == ESwagTok::QuestionDot;
			if (!bPanic) E->Args = CallArguments();
			return MoveTemp(E);
		}
		case ESwagTok::LBracket:
		{
			auto E = MakeUnique<FSwagIndexExpr>(Op.Span);
			E->Target = MoveTemp(Left);
			E->Index = NestedExpression();
			Expect(ESwagTok::RBracket, TEXT("Expected ']' after the index"));
			return MoveTemp(E);
		}
		case ESwagTok::Bang:
		{
			auto E = MakeUnique<FSwagUnwrapExpr>(Op.Span);
			E->Operand = MoveTemp(Left);
			return MoveTemp(E);
		}
		default:
		{
			auto E = MakeUnique<FSwagBinaryExpr>(Op.Span);
			E->Op = ToBinary(Op.Kind);
			E->Left = MoveTemp(Left);
			E->Right = ParsePrecedence(Next(InfixPrec(Op)));
			return MoveTemp(E);
		}
		}
	}
};
} // namespace

FSwagAst Swag::Parse(FStringView Source, const FSwagDialect& /*Dialect*/, TArray<FSwagDiagnostic>& OutDiagnostics)
{
	return FParser(SwagLexer::Lex(Source, OutDiagnostics), OutDiagnostics).Run();
}
