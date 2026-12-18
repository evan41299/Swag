#include "SwagAst.h"

namespace
{
const TCHAR* Symbol(ESwagBinary Op)
{
	switch (Op)
	{
	case ESwagBinary::Add: return TEXT("+");  case ESwagBinary::Sub: return TEXT("-");
	case ESwagBinary::Mul: return TEXT("*");  case ESwagBinary::Div: return TEXT("/");
	case ESwagBinary::Mod: return TEXT("%");  case ESwagBinary::Eq:  return TEXT("==");
	case ESwagBinary::Ne:  return TEXT("!="); case ESwagBinary::Lt:  return TEXT("<");
	case ESwagBinary::Le:  return TEXT("<="); case ESwagBinary::Gt:  return TEXT(">");
	default:               return TEXT(">=");
	}
}

const TCHAR* Symbol(ESwagAssignOp Op)
{
	switch (Op)
	{
	case ESwagAssignOp::Add: return TEXT("+=");
	case ESwagAssignOp::Sub: return TEXT("-=");
	case ESwagAssignOp::Mul: return TEXT("*=");
	case ESwagAssignOp::Div: return TEXT("/=");
	case ESwagAssignOp::Mod: return TEXT("%=");
	default:                 return TEXT("=");
	}
}

FString ParamList(const TArray<FSwagParam>& List)
{
	TArray<FString> Params;
	for (const FSwagParam& P : List) Params.Add(P.Type.IsSet() ? P.Type.ToString() + TEXT(" ") + P.Name : P.Name);
	return FString::Join(Params, TEXT(", "));
}

FString HandlerLabel(const FSwagWhenStmt& W)
{
	FString Label = W.Device.IsEmpty() ? TEXT("when ") + W.Event : FString::Printf(TEXT("when %s.%s"), *W.Device, *W.Event);
	if (W.bParams) Label += TEXT("(") + ParamList(W.Params) + TEXT(")");
	return Label;
}

FString Signature(const FSwagFnStmt& Fn)
{
	TArray<FString> Params;
	for (const FSwagParam& P : Fn.Params)
	{
		Params.Add(P.Type.IsSet() ? P.Type.ToString() + TEXT(" ") + P.Name : P.Name);
	}
	const FString Return = Fn.ReturnType.IsSet() ? Fn.ReturnType.ToString() : FString(TEXT("auto"));
	return FString::Printf(TEXT("%s%s %s(%s)"), Fn.bAsync ? TEXT("async ") : TEXT(""), *Return, *Fn.Name, *FString::Join(Params, TEXT(", ")));
}

/** Null-safe so it can show trees for code that is still being typed. */
class FTreePrinter
{
public:
	FString Out;

	void Stmt(const FSwagStmt* S, int32 D)
	{
		if (!S) { Line(D, TEXT("<error>")); return; }
		switch (S->Kind)
		{
		case ESwagStmt::Expr:
			Line(D, TEXT("expression"));
			Expr(SwagCast<FSwagExprStmt>(*S).Expr.Get(), D + 1);
			break;
		case ESwagStmt::Var:
		{
			const FSwagVarStmt& V = SwagCast<FSwagVarStmt>(*S);
			Line(D, FString::Printf(TEXT("%s %s %s"), V.bArg ? TEXT("arg") : TEXT("declare"), *V.Type.ToString(), *V.Name));
			if (V.Init) Expr(V.Init.Get(), D + 1);
			break;
		}
		case ESwagStmt::Assign:
		{
			const FSwagAssignStmt& A = SwagCast<FSwagAssignStmt>(*S);
			Line(D, FString::Printf(TEXT("assign %s%s"), Symbol(A.Op), A.bExpectArray ? TEXT(" (array)") : TEXT("")));
			Expr(A.Target.Get(), D + 1);
			Expr(A.Value.Get(), D + 1);
			break;
		}
		case ESwagStmt::Block:
			Line(D, TEXT("block"));
			for (const FSwagStmtPtr& Child : SwagCast<FSwagBlockStmt>(*S).Body) Stmt(Child.Get(), D + 1);
			break;
		case ESwagStmt::If:
		{
			const FSwagIfStmt& I = SwagCast<FSwagIfStmt>(*S);
			if (I.bBind) Line(D, FString::Printf(TEXT("if %s %s is present"), *I.BindType.ToString(), *I.BindName));
			else Line(D, TEXT("if"));
			Expr(I.Cond.Get(), D + 1);
			Stmt(I.Then.Get(), D + 1);
			if (I.Else)
			{
				Line(D, TEXT("else"));
				Stmt(I.Else.Get(), D + 1);
			}
			break;
		}
		case ESwagStmt::While:
		{
			const FSwagWhileStmt& W = SwagCast<FSwagWhileStmt>(*S);
			Line(D, TEXT("while"));
			Expr(W.Cond.Get(), D + 1);
			Stmt(W.Body.Get(), D + 1);
			break;
		}
		case ESwagStmt::Break:    Line(D, TEXT("break")); break;
		case ESwagStmt::Continue: Line(D, TEXT("continue")); break;
		case ESwagStmt::Repeat:
		{
			const FSwagRepeatStmt& R = SwagCast<FSwagRepeatStmt>(*S);
			Line(D, R.Until ? TEXT("repeat until") : TEXT("repeat"));
			Expr(R.Until ? R.Until.Get() : R.Count.Get(), D + 1);
			Stmt(R.Body.Get(), D + 1);
			break;
		}
		case ESwagStmt::Foreach:
		{
			const FSwagForeachStmt& F = SwagCast<FSwagForeachStmt>(*S);
			Line(D, F.ValueVar.IsEmpty() ? FString::Printf(TEXT("foreach %s in"), *F.Var) : FString::Printf(TEXT("foreach %s, %s in"), *F.Var, *F.ValueVar));
			Expr(F.Items.Get(), D + 1);
			Stmt(F.Body.Get(), D + 1);
			break;
		}
		case ESwagStmt::Return:
		{
			const FSwagReturnStmt& R = SwagCast<FSwagReturnStmt>(*S);
			Line(D, TEXT("return"));
			if (R.Value) Expr(R.Value.Get(), D + 1);
			break;
		}
		case ESwagStmt::Await:
		{
			const FSwagAwaitStmt& A = SwagCast<FSwagAwaitStmt>(*S);
			Line(D, FString::Printf(TEXT("await .%s"), *A.Event));
			Expr(A.Device.Get(), D + 1);
			break;
		}
		case ESwagStmt::Fn:
		{
			const FSwagFnStmt& F = SwagCast<FSwagFnStmt>(*S);
			Line(D, Signature(F));
			Stmt(F.Body.Get(), D + 1);
			break;
		}
		case ESwagStmt::When:
		{
			const FSwagWhenStmt& W = SwagCast<FSwagWhenStmt>(*S);
			Line(D, HandlerLabel(W));
			Stmt(W.Body.Get(), D + 1);
			break;
		}
		case ESwagStmt::Event:
		{
			const FSwagEventStmt& E = SwagCast<FSwagEventStmt>(*S);
			Line(D, FString::Printf(TEXT("event %s(%s)"), *E.Name, *ParamList(E.Params)));
			break;
		}
		case ESwagStmt::Emit:
		{
			const FSwagEmitStmt& E = SwagCast<FSwagEmitStmt>(*S);
			Line(D, TEXT("emit ") + E.Event);
			for (const FSwagExprPtr& A : E.Args) Expr(A.Get(), D + 1);
			break;
		}
		case ESwagStmt::Enum:
		{
			const FSwagEnumStmt& E = SwagCast<FSwagEnumStmt>(*S);
			Line(D, FString::Printf(TEXT("enum %s {%s}"), *E.Name, *FString::Join(E.Members, TEXT(", "))));
			break;
		}
		case ESwagStmt::Struct:
		{
			const FSwagStructStmt& St = SwagCast<FSwagStructStmt>(*S);
			Line(D, TEXT("struct ") + St.Name);
			for (const FSwagField& Field : St.Fields)
			{
				Line(D + 1, (Field.Type.IsSet() ? Field.Type.ToString() + TEXT(" ") : FString()) + Field.Name + (Field.Default ? TEXT(" = ...") : TEXT("")));
			}
			break;
		}
		case ESwagStmt::Import:
		{
			const FSwagImportStmt& I = SwagCast<FSwagImportStmt>(*S);
			Line(D, I.bInclude ? FString::Printf(TEXT("include \"%s\""), *I.Path) : FString::Printf(TEXT("import %s as %s"), *I.Path, *I.Alias));
			break;
		}
		}
	}

private:
	void Line(int32 Depth, const FString& Text)
	{
		Out += FString::ChrN(Depth * 2, TEXT(' '));
		Out += Text;
		Out += TEXT('\n');
	}

	void Args(const TArray<FSwagExprPtr>& InArgs, int32 D)
	{
		if (InArgs.IsEmpty()) return;
		Line(D, TEXT("args"));
		for (const FSwagExprPtr& Arg : InArgs) Expr(Arg.Get(), D + 1);
	}

	void Expr(const FSwagExpr* E, int32 D)
	{
		if (!E) { Line(D, TEXT("<error>")); return; }
		switch (E->Kind)
		{
		case ESwagExpr::Int:    Line(D, FString::Printf(TEXT("int %lld"), static_cast<long long>(SwagCast<FSwagIntExpr>(*E).Value))); break;
		case ESwagExpr::Float:  Line(D, TEXT("float ") + FString::SanitizeFloat(SwagCast<FSwagFloatExpr>(*E).Value)); break;
		case ESwagExpr::String: Line(D, FString::Printf(TEXT("text \"%s\""), *SwagCast<FSwagStringExpr>(*E).Value)); break;
		case ESwagExpr::Bool:   Line(D, SwagCast<FSwagBoolExpr>(*E).Value ? TEXT("true") : TEXT("false")); break;
		case ESwagExpr::Null:   Line(D, TEXT("null")); break;
		case ESwagExpr::Me:     Line(D, TEXT("me")); break;
		case ESwagExpr::Name:   Line(D, TEXT("name ") + SwagCast<FSwagNameExpr>(*E).Name); break;
		case ESwagExpr::Interp:
			Line(D, TEXT("text with values"));
			for (const FSwagExprPtr& Part : SwagCast<FSwagInterpExpr>(*E).Parts) Expr(Part.Get(), D + 1);
			break;
		case ESwagExpr::Unary:
		{
			const FSwagUnaryExpr& U = SwagCast<FSwagUnaryExpr>(*E);
			Line(D, U.Op == ESwagUnary::Neg ? TEXT("negate") : TEXT("not"));
			Expr(U.Operand.Get(), D + 1);
			break;
		}
		case ESwagExpr::Binary:
		{
			const FSwagBinaryExpr& B = SwagCast<FSwagBinaryExpr>(*E);
			Line(D, FString::Printf(TEXT("binary %s"), Symbol(B.Op)));
			Expr(B.Left.Get(), D + 1);
			Expr(B.Right.Get(), D + 1);
			break;
		}
		case ESwagExpr::Logical:
		{
			const FSwagLogicalExpr& L = SwagCast<FSwagLogicalExpr>(*E);
			Line(D, L.bAnd ? TEXT("and") : TEXT("or"));
			Expr(L.Left.Get(), D + 1);
			Expr(L.Right.Get(), D + 1);
			break;
		}
		case ESwagExpr::Ternary:
		{
			const FSwagTernaryExpr& T = SwagCast<FSwagTernaryExpr>(*E);
			Line(D, TEXT("choose ? :"));
			Expr(T.Cond.Get(), D + 1);
			Expr(T.Then.Get(), D + 1);
			Expr(T.Else.Get(), D + 1);
			break;
		}
		case ESwagExpr::Coalesce:
		{
			const FSwagCoalesceExpr& C = SwagCast<FSwagCoalesceExpr>(*E);
			Line(D, TEXT("?? (default if null)"));
			Expr(C.Left.Get(), D + 1);
			Expr(C.Right.Get(), D + 1);
			break;
		}
		case ESwagExpr::Unwrap:
			Line(D, TEXT("! (must not be null)"));
			Expr(SwagCast<FSwagUnwrapExpr>(*E).Operand.Get(), D + 1);
			break;
		case ESwagExpr::Call:
		{
			const FSwagCallExpr& C = SwagCast<FSwagCallExpr>(*E);
			Line(D, FString::Printf(TEXT("call %s"), *C.Callee));
			Args(C.Args, D + 1);
			break;
		}
		case ESwagExpr::Method:
		{
			const FSwagMethodExpr& M = SwagCast<FSwagMethodExpr>(*E);
			Line(D, FString::Printf(TEXT("%s%s"), M.bSafe ? TEXT("?.") : TEXT("."), *M.Method));
			Line(D + 1, TEXT("on"));
			Expr(M.Target.Get(), D + 2);
			Args(M.Args, D + 1);
			break;
		}
		case ESwagExpr::Index:
		{
			const FSwagIndexExpr& I = SwagCast<FSwagIndexExpr>(*E);
			Line(D, TEXT("index [ ]"));
			Expr(I.Target.Get(), D + 1);
			Expr(I.Index.Get(), D + 1);
			break;
		}
		case ESwagExpr::Array:
			Line(D, TEXT("array"));
			for (const FSwagExprPtr& Item : SwagCast<FSwagArrayExpr>(*E).Items) Expr(Item.Get(), D + 1);
			break;
		case ESwagExpr::Map:
		{
			const FSwagMapExpr& M = SwagCast<FSwagMapExpr>(*E);
			Line(D, TEXT("map"));
			for (int32 i = 0; i < M.Keys.Num(); ++i)
			{
				Expr(M.Keys[i].Get(), D + 1);
				Expr(M.Values[i].Get(), D + 2);
			}
			break;
		}
		}
	}
};
} // namespace

FString Swag::DumpTree(const FSwagAst& Ast)
{
	FTreePrinter Printer;
	for (const FSwagStmtPtr& S : Ast.Statements) Printer.Stmt(S.Get(), 0);
	return MoveTemp(Printer.Out);
}

TArray<FSwagSymbol> Swag::Outline(const FSwagAst& Ast)
{
	using EKind = FSwagSymbol::EKind;
	TArray<FSwagSymbol> Out;
	TSet<FString> Seen;
	for (const FSwagStmtPtr& S : Ast.Statements)
	{
		switch (S->Kind)
		{
		case ESwagStmt::Var:
		{
			const FSwagVarStmt& V = SwagCast<FSwagVarStmt>(*S);
			const FString Typed = V.Type.IsSet() ? V.Type.ToString() + TEXT(" ") + V.Name : V.Name;
			Out.Add({ V.bArg ? EKind::Arg : EKind::Variable, V.bArg ? TEXT("arg ") + Typed : Typed, V.Span });
			Seen.Add(V.Name);
			break;
		}
		case ESwagStmt::Assign:
		{
			const FSwagAssignStmt& A = SwagCast<FSwagAssignStmt>(*S);
			if (A.Op != ESwagAssignOp::Set || A.Target->Kind != ESwagExpr::Name) break;
			const FString& Name = SwagCast<FSwagNameExpr>(*A.Target).Name;
			if (!Seen.Contains(Name))
			{
				Out.Add({ EKind::Variable, Name, A.Span }); // first use declares it
				Seen.Add(Name);
			}
			break;
		}
		case ESwagStmt::Fn:
			Out.Add({ EKind::Function, Signature(SwagCast<FSwagFnStmt>(*S)), S->Span });
			break;
		case ESwagStmt::When:
		{
			const FSwagWhenStmt& W = SwagCast<FSwagWhenStmt>(*S);
			Out.Add({ EKind::Handler, HandlerLabel(W), W.Span });
			break;
		}
		case ESwagStmt::Event:
		{
			const FSwagEventStmt& E = SwagCast<FSwagEventStmt>(*S);
			Out.Add({ EKind::Event, FString::Printf(TEXT("event %s(%s)"), *E.Name, *ParamList(E.Params)), S->Span });
			break;
		}
		case ESwagStmt::Enum:
			Out.Add({ EKind::Enum, TEXT("enum ") + SwagCast<FSwagEnumStmt>(*S).Name, S->Span });
			break;
		case ESwagStmt::Struct:
			Out.Add({ EKind::Struct, TEXT("struct ") + SwagCast<FSwagStructStmt>(*S).Name, S->Span });
			break;
		default:
			break;
		}
	}
	return Out;
}
