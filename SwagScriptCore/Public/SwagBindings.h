#pragma once

#include "SwagPlatform.h"
#include "SwagCompiler.h"

/**
 * How a game tells SwagScript about its devices. Two interfaces, both in the core:
 *   ISwagSchema (SwagCompiler.h)  what exists - for the compiler, the IDE's completion and the Devices app
 *   ISwagHost   (SwagVM.h)        doing it    - for the VM, while a program runs
 *
 * An engine implements them however it likes. Unreal reads Blueprint functions by reflection (SwagBridge);
 * an engine without reflection registers C++ lambdas in an FSwagNativeDevices table instead.
 */

/** One input of a device function. */
struct FSwagParamInfo
{
	FName Name;
	FString TypeName;                                  // "int", "float", "true/false", "text", "color", or "unsupported value"
	FSwagValue::EType Type = FSwagValue::EType::Null;  // what a typed word must become (SwagArgs::ParseWord); Null = any value
};

/** A device function's shape: what to pass, what comes back, and what it does. */
struct FSwagFunctionInfo
{
	FName Name;
	TArray<FSwagParamInfo> Params;
	FString ReturnType; // empty = returns nothing
	FString Tooltip;
};

namespace SwagBindings
{
	/** The name players see for a value type: "int", "float", "true/false", "text", "color"; Null = "any value". */
	SWAGSCRIPTCORE_API const TCHAR* FriendlyType(FSwagValue::EType Type);

	/** Shorthand for building an FSwagParamInfo: Param("power", FSwagValue::EType::Float). */
	SWAGSCRIPTCORE_API FSwagParamInfo Param(const TCHAR* Name, FSwagValue::EType Type);
}

/** A device function written in C++. Args already match its FSwagFunctionInfo (count and types). */
using FSwagNativeFunction = TFunction<bool(TConstArrayView<FSwagValue> Args, FSwagValue& OutResult, FString& OutError)>;

/**
 * Devices made of C++ functions, for engines without reflection (and C++ devices in Unreal).
 *
 *   Devices.AddDevice(FName("lamp"));
 *   Devices.AddFunction(FName("lamp"), { FName("setPower"), { SwagBindings::Param("power", EType::Float) } },
 *       [&Lamp](TConstArrayView<FSwagValue> Args, FSwagValue&, FString&) { Lamp.Power = Args[0].F; return true; });
 *
 * It's an ISwagSchema, so the compiler checks scripts against it. Forward the VM's ISwagHost::CallMethod to Call.
 * Like the Unreal bridge, `lamp.power` with no function called power reads getPower().
 */
class SWAGSCRIPTCORE_API FSwagNativeDevices : public ISwagSchema
{
public:
	/** False if a device already has that name. */
	bool AddDevice(FName Device);
	void RemoveDevice(FName Device);

	/** Adds Info.Name to Device (replacing one with the same name). False if there's no such device. */
	bool AddFunction(FName Device, const FSwagFunctionInfo& Info, FSwagNativeFunction Function);

	/** Checks the argument count and types (an int is fine where a float is wanted), then calls it. */
	bool Call(FName Device, FName Function, TConstArrayView<FSwagValue> Args, FSwagValue& OutResult, FString& OutError) const;

	// ISwagSchema
	virtual bool HasDevice(FName Device) const override;
	virtual void DeviceNames(TArray<FName>& Out) const override;
	virtual int32 MethodArity(FName Device, FName Method) const override;
	virtual void MethodNames(FName Device, TArray<FName>& Out) const override;
	virtual bool DescribeMethod(FName Device, FName Method, FSwagFunctionInfo& OutInfo) const override;

private:
	struct FFunction
	{
		FSwagFunctionInfo Info;
		FSwagNativeFunction Body;
	};
	struct FDevice
	{
		FName Name;
		TArray<FFunction> Functions;
	};

	const FDevice* FindDevice(FName Device) const;
	const FFunction* FindFunction(FName Device, FName Function) const;

	TArray<FDevice> Devices; // a room has tens of devices, not thousands: a plain list keeps the order players added them
};
