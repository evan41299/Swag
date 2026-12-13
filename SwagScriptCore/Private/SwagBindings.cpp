#include "SwagBindings.h"

using EType = FSwagValue::EType;

const TCHAR* SwagBindings::FriendlyType(EType Type)
{
	switch (Type)
	{
	case EType::Bool:   return TEXT("true/false");
	case EType::Int:    return TEXT("int");
	case EType::Float:  return TEXT("float");
	case EType::String: return TEXT("text");
	case EType::Color:  return TEXT("color");
	default:            return TEXT("any value");
	}
}

FSwagParamInfo SwagBindings::Param(const TCHAR* Name, EType Type)
{
	FSwagParamInfo P;
	P.Name = FName(Name);
	P.TypeName = FriendlyType(Type);
	P.Type = Type;
	return P;
}

// ---- registry ------------------------------------------------------------------------------------------

const FSwagNativeDevices::FDevice* FSwagNativeDevices::FindDevice(FName Device) const
{
	return Devices.FindByPredicate([Device](const FDevice& D) { return D.Name == Device; });
}

const FSwagNativeDevices::FFunction* FSwagNativeDevices::FindFunction(FName Device, FName Function) const
{
	const FDevice* D = FindDevice(Device);
	return D ? D->Functions.FindByPredicate([Function](const FFunction& F) { return F.Info.Name == Function; }) : nullptr;
}

bool FSwagNativeDevices::AddDevice(FName Device)
{
	if (Device.IsNone() || FindDevice(Device)) return false;
	Devices.AddDefaulted_GetRef().Name = Device;
	return true;
}

void FSwagNativeDevices::RemoveDevice(FName Device)
{
	Devices.RemoveAll([Device](const FDevice& D) { return D.Name == Device; });
}

bool FSwagNativeDevices::AddFunction(FName Device, const FSwagFunctionInfo& Info, FSwagNativeFunction Function)
{
	const int32 Index = Devices.IndexOfByPredicate([Device](const FDevice& D) { return D.Name == Device; });
	if (Index == INDEX_NONE) return false;
	TArray<FFunction>& Functions = Devices[Index].Functions;
	Functions.RemoveAll([&Info](const FFunction& F) { return F.Info.Name == Info.Name; });
	FFunction& Added = Functions.AddDefaulted_GetRef();
	Added.Info = Info;
	Added.Body = MoveTemp(Function);
	return true;
}

bool FSwagNativeDevices::Call(FName Device, FName Function, TConstArrayView<FSwagValue> Args, FSwagValue& OutResult, FString& OutError) const
{
	if (!FindDevice(Device))
	{
		OutError = FString::Printf(TEXT("The device '%s' isn't in the room anymore"), *Device.ToString());
		return false;
	}
	const FFunction* Fn = FindFunction(Device, Function);
	if (!Fn && Args.IsEmpty()) Fn = FindFunction(Device, FName(*(TEXT("get") + Function.ToString()))); // lamp.power -> getPower()
	if (!Fn)
	{
		OutError = FString::Printf(TEXT("'%s' doesn't have a function called '%s'"), *Device.ToString(), *Function.ToString());
		return false;
	}

	const TArray<FSwagParamInfo>& Params = Fn->Info.Params;
	if (Args.Num() != Params.Num())
	{
		OutError = FString::Printf(TEXT("%s() takes %d argument%s, but got %d"),
			*Fn->Info.Name.ToString(), Params.Num(), Params.Num() == 1 ? TEXT("") : TEXT("s"), Args.Num());
		return false;
	}

	// The same rules as the Unreal bridge: exact types, except an int may go where a float is wanted.
	TArray<FSwagValue> Checked;
	Checked.Reserve(Args.Num());
	for (int32 i = 0; i < Args.Num(); ++i)
	{
		const FSwagValue& V = Args[i];
		const EType Want = Params[i].Type;
		if (Want == EType::Float && V.Type == EType::Int) Checked.Add(FSwagValue::MakeFloat(V.AsDouble()));
		else if (Want == EType::Null || V.Type == Want) Checked.Add(V);
		else
		{
			OutError = FString::Printf(TEXT("'%s' needs a %s, but got %s"), *Params[i].Name.ToString(), SwagBindings::FriendlyType(Want), *V.Described());
			return false;
		}
	}
	OutResult = FSwagValue();
	return Fn->Body(TConstArrayView<FSwagValue>(Checked.GetData(), Checked.Num()), OutResult, OutError);
}

// ---- ISwagSchema ---------------------------------------------------------------------------------------

bool FSwagNativeDevices::HasDevice(FName Device) const
{
	return FindDevice(Device) != nullptr;
}

void FSwagNativeDevices::DeviceNames(TArray<FName>& Out) const
{
	for (const FDevice& D : Devices) Out.Add(D.Name);
}

int32 FSwagNativeDevices::MethodArity(FName Device, FName Method) const
{
	const FFunction* Fn = FindFunction(Device, Method);
	return Fn ? Fn->Info.Params.Num() : INDEX_NONE;
}

void FSwagNativeDevices::MethodNames(FName Device, TArray<FName>& Out) const
{
	if (const FDevice* D = FindDevice(Device))
	{
		for (const FFunction& F : D->Functions) Out.Add(F.Info.Name);
	}
}

bool FSwagNativeDevices::DescribeMethod(FName Device, FName Method, FSwagFunctionInfo& OutInfo) const
{
	const FFunction* Fn = FindFunction(Device, Method);
	if (Fn) OutInfo = Fn->Info;
	return Fn != nullptr;
}
