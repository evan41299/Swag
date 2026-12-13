// VM micro-benchmarks: how long one instruction takes, per kind of work. Build with bench.sh (-O2).
// Numbers come from the g++ shim, not Unreal: treat them as relative costs, not exact UE timings.
#include "SwagCompiler.h"
#include "SwagVM.h"
#include <chrono>
#include <cstdio>

struct FBenchRoom : ISwagSchema, ISwagHost
{
	bool HasDevice(FName D) const override { return D == FName("lamp"); }
	void DeviceNames(TArray<FName>& Out) const override { Out.Add(FName("lamp")); }
	int32 MethodArity(FName D, FName M) const override { return HasDevice(D) && M == FName("toggle") ? 0 : INDEX_NONE; }
	void MethodNames(FName, TArray<FName>& Out) const override { Out.Add(FName("toggle")); }
	// A device call that does nothing: measures the VM's side of the call only (Unreal adds ProcessEvent + the Blueprint).
	bool CallMethod(FName, FName, TConstArrayView<FSwagValue>, FSwagValue& Out, FString&) override { Out = FSwagValue(); return true; }
	bool IsDeviceAlive(FName) const override { return true; }
	void Print(const FString&) override {}
	void RuntimeError(const FSwagDiagnostic& E) override { printf("  RUNTIME %s\n", E.ToString().S.c_str()); }
};

static void Bench(const char* Name, const char* Source, int64 Iterations)
{
	FBenchRoom Room;
	FSwagCompileResult R = Swag::Compile(Source, FSwagDialect(), Room, nullptr, FString("/bench.swag"));
	for (auto& D : R.Diagnostics) if (D.IsError()) { printf("%-28s %s\n", Name, D.ToString().S.c_str()); return; }
	FSwagRunner Runner(R.Program.ToSharedRef());
	int64 Instructions = 0;
	const auto Start = std::chrono::steady_clock::now();
	while (Runner.NumFibers() > 0 && !Runner.HasFailed())
	{
		Runner.Tick(1.0 / 60.0, 1000000, Room);
		Instructions += Runner.InstructionsLastTick();
	}
	const double Ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - Start).count();
	printf("%-28s %6.1f ns/instr  %5.1f instr/iteration  %7.0f ns/iteration  %6.0fk instr/ms\n",
		Name, Ms * 1e6 / Instructions, double(Instructions) / Iterations, Ms * 1e6 / Iterations, Instructions / Ms / 1000.0);
}

int main()
{
	const int64 N = 200000;
	printf("%lld iterations each\n", (long long)N);
	Bench("empty loop (globals)", "n is 0\nwhile n < 200000\n    n++\n", N);
	Bench("empty loop (locals)", "void f()\n    n is 0\n    while n < 200000\n        n++\nf()\n", N);
	Bench("int math", "void f()\n    n is 0\n    x is 0\n    while n < 200000\n        x = (x * 3 + n) % 1000\n        n++\nf()\n", N);
	Bench("float math + sqrt", "void f()\n    n is 0\n    x is 0.0\n    while n < 200000\n        x = sqrt(x + 2.5)\n        n++\nf()\n", N);
	Bench("function call", "int plus(int a, int b)\n    return a + b\nvoid f()\n    n is 0\n    x is 0\n    while n < 200000\n        x = plus(x, 1)\n        n++\nf()\n", N);
	Bench("string interpolation", "void f()\n    n is 0\n    s is \"\"\n    while n < 200000\n        s = \"n is {n}\"\n        n++\nf()\n", N);
	Bench("new array (heap + GC)", "void f()\n    n is 0\n    while n < 200000\n        a are 1, 2, 3\n        n++\nf()\n", N);
	Bench("new struct", "struct P { int x; int y }\nvoid f()\n    n is 0\n    while n < 200000\n        p is P(1, 2)\n        n++\nf()\n", N);
	Bench("array index read", "void f()\n    a are 1, 2, 3, 4\n    n is 0\n    x is 0\n    while n < 200000\n        x = a[n % 4]\n        n++\nf()\n", N);
	Bench("device call (VM side)", "void f()\n    n is 0\n    while n < 200000\n        lamp.toggle()\n        n++\nf()\n", N);
	return 0;
}
