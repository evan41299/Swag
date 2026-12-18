// Standalone tests for SwagScriptCore: compile + run scripts against a fake room.
#include "SwagAst.h"
#include "SwagCompiler.h"
#include "SwagVM.h"
#include "SwagFileSystem.h"
#include "SwagBindings.h"
#include <map>

struct FRoom : ISwagSchema, ISwagHost
{
	// device -> method -> arity
	std::map<std::string, std::map<std::string, int>> Devices = {
		{ "lamp", { { "toggle", 0 }, { "ison", 0 }, { "setlevel", 1 }, { "getlevel", 0 } } },
		{ "door", { { "isopen", 0 } } },
		{ "kettle", { { "boil", 0 } } },
		{ "shop", { { "getprices", 0 }, { "getnames", 0 }, { "many", 1 } } }, // collections built by the host (SwagHeap)
	};
	std::vector<std::string> Log;
	bool bLampOn = false;
	FSwagValue LampLevel = FSwagValue::MakeInt(0);

	static std::string Lower(std::string S) { for (char& C : S) C = (char)std::tolower((unsigned char)C); return S; }

	bool HasDevice(FName D) const override { return Devices.count(Lower(D.S)) > 0; }
	void DeviceNames(TArray<FName>& Out) const override { for (auto& [K, V] : Devices) Out.Add(FName(K.c_str())); }
	int32 MethodArity(FName D, FName M) const override
	{
		auto It = Devices.find(Lower(D.S));
		if (It == Devices.end()) return INDEX_NONE;
		auto Mt = It->second.find(Lower(M.S));
		return Mt == It->second.end() ? INDEX_NONE : Mt->second;
	}
	void MethodNames(FName D, TArray<FName>& Out) const override
	{
		auto It = Devices.find(Lower(D.S));
		if (It != Devices.end()) for (auto& [K, V] : It->second) Out.Add(FName(K.c_str()));
	}

	FSwagRunner* Runner = nullptr;
	bool CallMethod(FName D, FName M, TConstArrayView<FSwagValue> Args, FSwagValue& Out, FString& Err) override
	{
		std::string Dev = Lower(D.S), Method = Lower(M.S);
		if (!HasDevice(D)) { Err = FString::Printf("The device '%s' isn't in the room anymore", D.S.c_str()); return false; }
		if (MethodArity(D, M) == INDEX_NONE && Args.Num() == 0 && MethodArity(D, FName(("get" + Method).c_str())) == 0)
		{
			Method = "get" + Method; M = FName(Method.c_str()); // property read: level -> getlevel
		}
		if (MethodArity(D, M) == INDEX_NONE) { Err = FString::Printf("'%s' doesn't have a function called '%s'", D.S.c_str(), M.S.c_str()); return false; }
		std::string Line = Dev + "." + Method + "(";
		for (int32 i = 0; i < Args.Num(); ++i) Line += (i ? ", " : "") + Args[i].ToString().S;
		Log.push_back(Line + ")");
		if (Dev == "lamp" && Method == "toggle") { bLampOn = !bLampOn; if (Runner) Runner->Emit(FName("lamp"), FName("toggled")); }
		if (Dev == "lamp" && Method == "ison") Out = FSwagValue::MakeBool(bLampOn);
		if (Dev == "lamp" && Method == "setlevel") LampLevel = Args[0];
		if (Dev == "lamp" && Method == "getlevel") Out = LampLevel;
		if (Dev == "door" && Method == "isopen") Out = FSwagValue::MakeBool(true);
		if (Dev == "shop" && Method == "getnames") Out = SwagHeap::NewArray({ FSwagValue::MakeString(FString("axe")), FSwagValue::MakeString(FString("rope")) });
		if (Dev == "shop" && Method == "getprices")
		{
			FSwagValue Tags = SwagHeap::NewArray({ FSwagValue::MakeString(FString("sharp")) }); // made first: must survive the map's allocation
			Out = SwagHeap::NewMap(); // filled after: Tags is only kept alive by the host-call pin meanwhile
			SwagMap::Set(*Out.Array, FSwagValue::MakeString(FString("axe")), FSwagValue::MakeInt(12));
			SwagMap::Set(*Out.Array, FSwagValue::MakeString(FString("tags")), Tags);
		}
		if (Dev == "shop" && Method == "many")
		{
			TArray<FSwagValue> Items;
			for (int64 i = 0; i < Args[0].I; ++i) Items.Add(FSwagValue::MakeInt(i));
			Out = SwagHeap::NewArray(MoveTemp(Items));
		}
		return true;
	}
	bool IsDeviceAlive(FName D) const override { return HasDevice(D); }
	void Print(const FString& T) override { Log.push_back("print: " + T.S); }
	void RuntimeError(const FSwagDiagnostic& E) override { Log.push_back("RUNTIME " + E.ToString().S); }
};

static int Failures = 0;

static void Expect(bool bOk, const std::string& What)
{
	if (!bOk) { ++Failures; printf("  FAIL: %s\n", What.c_str()); }
}

static bool Contains(const std::vector<std::string>& Lines, const std::string& Needle)
{
	for (auto& L : Lines) if (L.find(Needle) != std::string::npos) return true;
	return false;
}

/** Compiles and runs Source; returns diagnostics + log lines. */
/** In-memory disk for import tests: path -> text. Paths are checked like the real one. */
struct FMemoryFS : ISwagFileSystem
{
	std::map<std::string, std::string> Files;
	static std::string Key(FStringView P) { FString N; if (!SwagPath::Normalize(P, N)) return std::string(); std::string K = N.S; for (char& C : K) C = (char)std::tolower((unsigned char)C); return K; }
	bool Read(FStringView P, FString& Out, FString& Err) const override
	{
		auto It = Files.find(Key(P));
		if (It == Files.end()) { FString N; SwagPath::Normalize(P, N); Err = FString::Printf("There's no file %s", N.S.c_str()); return false; }
		Out = FString(It->second); return true;
	}
	bool Write(FStringView P, const FString& T, FString&) override { Files[Key(P)] = T.S; return true; }
	bool Delete(FStringView P, FString&) override { return Files.erase(Key(P)) > 0; }
	bool Exists(FStringView P) const override { return Files.count(Key(P)) > 0; }
	void List(FStringView, FStringView, TArray<FString>&) const override {}
};
static FMemoryFS Disk;

static std::vector<std::string> Run(const char* Name, const char* Source, int Ticks = 20, bool bDump = false, const FSwagRunInputs& Inputs = FSwagRunInputs())
{
	printf("== %s\n", Name);
	FRoom Room;
	std::vector<std::string> Out;
	if (bDump)
	{
		TArray<FSwagDiagnostic> D;
		printf("%s", Swag::DumpTree(Swag::Parse(Source, FSwagDialect(), D)).S.c_str());
	}
	FSwagCompileResult R = Swag::Compile(Source, FSwagDialect(), Room, &Disk, FString("/main.swag"));
	for (auto& D : R.Diagnostics) { Out.push_back(D.ToString().S); printf("  %s\n", D.ToString().S.c_str()); }
	if (!R.Program) return Out;
	FSwagRunner Runner(R.Program.ToSharedRef(), FSwagRunnerLimits{ 50, 200 }, Inputs);
	Room.Runner = &Runner;
	for (int i = 0; i < Ticks && !Runner.HasFailed(); ++i) Runner.Tick(0.5, 2000, Room);
	for (auto& L : Room.Log) { Out.push_back(L); printf("  %s\n", L.c_str()); }
	return Out;
}


// ---- devices that are scripts: handles, calls between programs, events with values ---------------------

/**
 * A tiny game: entities known by number (handle devices), each with a name, a type and maybe a script. Types are
 * Entity (built-ins: ping, name, hp) plus whatever each script offers (Swag::Interface), like the engine does.
 */
struct FWorld : ISwagSchema, ISwagHost
{
	struct FThing
	{
		std::string Name, Type; // Type: the script's type ("Door"), or "Entity" for a plain one
		TSharedPtr<FSwagRunner> Runner;
		int64 Hp = 10;
		bool bAlive = true;
	};
	std::map<uint64, FThing> Things;
	std::map<std::string, std::string> Sources; // type -> script source
	std::vector<std::string> Log;

	static FSwagTypeInfo EntityInfo()
	{
		FSwagTypeInfo T;
		FSwagFunctionInfo Ping; Ping.Name = FName("ping"); Ping.ReturnType = "int"; T.Functions.Add(Ping);
		FSwagFunctionInfo Name; Name.Name = FName("getName"); Name.ReturnType = "text"; T.Functions.Add(Name);
		FSwagFunctionInfo Hp; Hp.Name = FName("getHp"); Hp.ReturnType = "int"; T.Functions.Add(Hp);
		FSwagEventInfo Hit; Hit.Name = FName("hit"); FSwagParamInfo Other; Other.Name = FName("other"); Other.TypeName = "Entity"; Hit.Params.Add(Other); T.Events.Add(Hit);
		return T;
	}
	bool DescribeType(FName Type, FSwagTypeInfo& Out) const override
	{
		Out = EntityInfo();
		if (FRoom::Lower(Type.S) == "entity") return true;
		for (auto& [Name, Source] : Sources)
		{
			if (FRoom::Lower(Name) != FRoom::Lower(Type.S)) continue;
			TArray<FSwagDiagnostic> D;
			const FSwagTypeInfo Script = Swag::Interface(Swag::Parse(FStringView(std::string_view(Source)), FSwagDialect(), D));
			Out.Functions.Append(Script.Functions);
			Out.Events.Append(Script.Events);
			return true;
		}
		return false;
	}
	FName SelfType() const override { return FName("Entity"); }
	bool HasClosedTypes() const override { return true; }
	bool HasDevice(FName) const override { return false; }
	void DeviceNames(TArray<FName>&) const override {}
	int32 MethodArity(FName, FName) const override { return INDEX_NONE; }
	void MethodNames(FName, TArray<FName>&) const override {}

	bool CallMethod(FName D, FName, TConstArrayView<FSwagValue>, FSwagValue&, FString& Err) override { Err = FString::Printf("no device %s", D.S.c_str()); return false; }
	bool IsDeviceAlive(FName) const override { return false; }
	void Print(const FString& T) override { Log.push_back("print: " + T.S); }
	void RuntimeError(const FSwagDiagnostic& E) override { Log.push_back("RUNTIME " + E.Message.S); }

	bool CallHandle(uint64 H, FName M, TConstArrayView<FSwagValue> Args, FSwagValue& Out, FString& Err) override
	{
		auto It = Things.find(H);
		if (It == Things.end() || !It->second.bAlive) { Err = "That entity is gone"; return false; }
		FThing& T = It->second;
		if (T.Runner)
		{
			const FSwagProgram& P = T.Runner->GetProgram();
			FName Fn = M;
			if (P.FindExport(Fn) == INDEX_NONE && Args.Num() == 0) Fn = FName(("get" + M.S).c_str());
			if (P.FindExport(Fn) != INDEX_NONE)
			{
				if (T.Runner->Call(Fn, Args, Out, Err, *this)) return true;
				Err = FString::Printf("%s (%s)", Err.S.c_str(), T.Type.c_str());
				return false;
			}
		}
		const std::string Method = FRoom::Lower(M.S);
		if (Method == "ping") { Out = FSwagValue::MakeInt(7); return true; }
		if (Method == "name" || Method == "getname") { Out = FSwagValue::MakeString(FString(T.Name)); return true; }
		if (Method == "hp" || Method == "gethp") { Out = FSwagValue::MakeInt(T.Hp); return true; }
		Err = FString::Printf("'%s' has no function '%s'", T.Name.c_str(), M.S.c_str());
		return false;
	}
	bool IsHandleAlive(uint64 H) const override { auto It = Things.find(H); return It != Things.end() && It->second.bAlive; }
	FString DescribeHandle(uint64 H) const override { auto It = Things.find(H); return It == Things.end() ? FString("?") : FString(It->second.Name); }
	FSwagValue FindDevice(const FString& Name) override
	{
		for (auto& [H, T] : Things) if (T.bAlive && T.Name == Name.S) return FSwagValue::MakeHandle(H);
		return FSwagValue();
	}
	bool EmitEvent(const FSwagValue& Device, FName Event, TConstArrayView<FSwagValue> Args, FString&) override
	{
		for (auto& [H, T] : Things) if (T.Runner) T.Runner->Emit(Device, Event, Args, *this); // a real game indexes listeners
		return true;
	}
	bool IsDeviceOfType(const FSwagValue& V, FName Type) const override
	{
		auto It = Things.find(V.GetHandle());
		return It != Things.end() && (FRoom::Lower(Type.S) == "entity" || FRoom::Lower(It->second.Type) == FRoom::Lower(Type.S));
	}

	/** Compiles Type's script (errors into Log) and puts it on a new entity; returns its handle (0 if it didn't compile). */
	uint64 Spawn(const std::string& Name, const std::string& Type, TArray<FSwagValue> ArgValues = {})
	{
		const uint64 H = 0x1000 + Things.size();
		FThing& T = Things[H];
		T.Name = Name;
		T.Type = Type;
		if (Type == "Entity") return H;
		FSwagCompileResult R = Swag::Compile(FStringView(std::string_view(Sources[Type])), FSwagDialect(), *this, nullptr, FString("/" + Type + ".swag"));
		for (auto& D : R.Diagnostics) Log.push_back(Type + ": " + D.ToString().S);
		if (!R.Program) return 0;
		FSwagRunInputs In;
		In.Me = FSwagValue::MakeHandle(H);
		In.Args = MoveTemp(ArgValues);
		T.Runner = MakeShared<FSwagRunner>(R.Program.ToSharedRef(), FSwagRunnerLimits(), In);
		return H;
	}
	void Tick(int N = 1)
	{
		for (int i = 0; i < N; ++i)
			for (auto& [H, T] : Things) if (T.Runner && T.bAlive && !T.Runner->HasFailed()) T.Runner->Tick(0.1, 3000, *this);
	}
	std::vector<std::string> Diagnose(const std::string& Type)
	{
		std::vector<std::string> Out;
		for (auto& D : Swag::Compile(FStringView(std::string_view(Sources[Type])), FSwagDialect(), *this, nullptr, FString("/x.swag")).Diagnostics) Out.push_back(D.ToString().S);
		for (auto& L : Out) printf("  %s\n", L.c_str());
		return Out;
	}
	void Dump(const char* Title) { printf("== %s\n", Title); for (auto& L : Log) printf("  %s\n", L.c_str()); }
};

static void ScriptDevices()
{
	// A door any script can open; it says who opened it, and tells everyone listening.
	const std::string Door = R"(
event opened(Entity by)
bool isOpen = false
int opens = 0

Entity open(Entity by)
    if isOpen
        return null
    isOpen = true
    opens++
    emit opened(by)
    return by

void close()
    isOpen = false

bool getIsOpen()
    return isOpen

int[] history()
    return [opens, opens * 10]

void _secret()
    print "private"

async void creak()
    wait 1

fn boom()
    return 1 / 0

fn forever()
    while true
        x = 1

fn slow()
    wait 1
    return 1

fn takes(xs)
    return xs.count

struct Point { int x }
fn makePoint()
    return Point(1)
)";
	const std::string Lever = R"(
arg Door door
arg int pulls = 1

when tick
    if pulls > 0
        pulls -= 1
        opener is door.open(me)
        again is door.open(me)
        print "opened by {opener}, open now {door.isOpen}, again gives {again}"
        h is door.history()
        junk = 0
        while junk < 50
            tmp = [1, 2, 3]
            junk++
        print "history {h} ping {door.ping()} name {door.name}"

when door.opened(by)
    print "heard: {door} opened by {by}"
)";
	{
		FWorld W;
		W.Sources["Door"] = Door;
		W.Sources["Lever"] = Lever;
		const uint64 D = W.Spawn("Front Door", "Door");
		Expect(W.Spawn("Lever A", "Lever", { FSwagValue::MakeHandle(D) }) && D, "the door and the lever compile");
		W.Tick(3);
		W.Dump("script devices: calls with results, events with values");
		Expect(Contains(W.Log, "print: opened by Lever A, open now true, again gives null"), "door.open(me) runs the door's function now and returns who opened it");
		Expect(Contains(W.Log, "print: history [1, 10] ping 7 name Front Door"), "an array from another script's heap survives GC; built-ins and getters still work");
		Expect(Contains(W.Log, "print: heard: Front Door opened by Lever A"), "emit opened(by) reaches `when door.opened(by)` with the value");
		Expect(!Contains(W.Log, "RUNTIME"), "...with no errors");
	}

	// Typed handler parameters filter; handles print by name; a gone entity counts as missing for ?. and ??
	{
		FWorld W;
		W.Sources["Door"] = Door;
		W.Sources["Guard"] = R"(
when me.hit(Door d)
    print "a door hit me: {d}"
when me.hit(other)
    print "something hit me: {other}"
when tick
    target is find("Back Door")
    print "found {target} valid {target.isValid}"
    got is target?.open(me) ?? "nothing"
    print "safe call gives {got}"
)";
		const uint64 G = W.Spawn("Guard", "Guard");
		const uint64 D = W.Spawn("Back Door", "Door");
		const uint64 Rock = W.Spawn("Rock", "Entity");
		Expect(G && D, "the guard and the door compile");
		if (!G || !D) { W.Dump("typed filters: didn't compile"); return; }
		W.Things[G].Runner->Emit(FSwagValue::MakeHandle(G), FName("hit"), TConstArrayView<FSwagValue>(nullptr, 0), W);
		const FSwagValue FromRock = FSwagValue::MakeHandle(Rock), FromDoor = FSwagValue::MakeHandle(D);
		W.Things[G].Runner->Emit(FSwagValue::MakeHandle(G), FName("hit"), TConstArrayView<FSwagValue>(&FromRock, 1), W);
		W.Things[G].Runner->Emit(FSwagValue::MakeHandle(G), FName("hit"), TConstArrayView<FSwagValue>(&FromDoor, 1), W);
		W.Tick(2); // `when tick` starts the frame after `on begin`
		W.Things[D].bAlive = false;
		W.Tick(1);
		W.Dump("typed filters, find, gone entities");
		Expect(Contains(W.Log, "print: a door hit me: Back Door") && !Contains(W.Log, "print: a door hit me: Rock"), "when me.hit(Door d) only runs for doors");
		Expect(Contains(W.Log, "print: something hit me: Rock") && Contains(W.Log, "print: something hit me: Back Door"), "an untyped parameter takes anything");
		Expect(Contains(W.Log, "print: something hit me: null"), "an event without values still starts a handler that takes some (they're null)");
		Expect(!Contains(W.Log, "print: a door hit me: null"), "...but not one whose typed parameter got no value");
		Expect(Contains(W.Log, "print: found Back Door valid true") && Contains(W.Log, "print: safe call gives Guard"), "find gives a handle; ?. calls it");
		Expect(Contains(W.Log, "print: safe call gives nothing") && Contains(W.Log, "print: found null valid false"), "a gone entity: find misses it, ?. and ?? skip it");
	}

	// await on a handle device; a device arg changed while running; what `when <variable>.event` listens to
	{
		FWorld W;
		W.Sources["Door"] = Door;
		W.Sources["Waiter"] = R"(
arg Door door
on begin
    await door.opened
    print "door opened, awaited"
when door.opened(by)
    print "handler for {door}"
)";
		const uint64 A = W.Spawn("Door A", "Door"), B = W.Spawn("Door B", "Door");
		const uint64 Waiter = W.Spawn("Waiter", "Waiter", { FSwagValue::MakeHandle(A) });
		FSwagRunner& R = *W.Things[Waiter].Runner;
		W.Tick(1);
		TArray<FSwagValue> Listened;
		R.ListenedDevices(FName("opened"), Listened);
		Expect(Listened.Num() == 1 && Listened[0].GetHandle() == A, "ListenedDevices: the variable's current device");
		Expect(R.SetArg(FName("door"), FSwagValue::MakeHandle(B)) && !R.SetArg(FName("door"), FSwagValue::MakeInt(3)), "a device arg takes a device (or null), nothing else");
		const FSwagValue Who = FSwagValue::MakeHandle(Waiter);
		FSwagValue Ignored;
		FString Err;
		Expect(W.Things[A].Runner->Call(FName("open"), TConstArrayView<FSwagValue>(&Who, 1), Ignored, Err, W), "C++ can call a script function directly (Call outside any running script)");
		W.Tick(1);
		Expect(!Contains(W.Log, "print: handler for Door A"), "after the arg changed, door A's event isn't heard");
		W.Things[B].Runner->Call(FName("open"), TConstArrayView<FSwagValue>(&Who, 1), Ignored, Err, W);
		W.Tick(2);
		W.Dump("await and changing device args");
		Expect(Contains(W.Log, "print: handler for Door B") && Contains(W.Log, "print: door opened, awaited"), "door B's is, and the await (on the arg's new value) wakes");
	}

	// The compiler checks typed devices against what their scripts offer
	{
		FWorld W;
		W.Sources["Door"] = Door;
		W.Sources["Bad"] = R"(
arg Door door
arg Dor typo
event rang(int times)
door.opne(me)
door.open()
door.open(me, 2)
door.creak()
door._secret()
x is door.open(me) + 1
emit rung(1)
emit rang("loud")
when door.opend(by)
    print by
when door.opened(by, extra)
    print by
when me.hit(other)
    print other.hp
when me.rang(n)
    print n
when tick(x)
    print x
)";
		const auto D = W.Diagnose("Bad");
		printf("== typed devices: compile errors\n");
		Expect(Contains(D, "There's no type called 'Dor'"), "an unknown type name is an error when the game knows every type");
		Expect(Contains(D, "'door' is a Door, which has no function called 'opne' - did you mean 'open'?"), "a typo in another script's function");
		Expect(Contains(D, "door.open() takes 1 argument, but got 0") && Contains(D, "door.open() takes 1 argument, but got 2"), "the number of values");
		Expect(Contains(D, "creak() is async (it can wait), so other scripts can't call it"), "async functions can't be called from another script");
		Expect(Contains(D, "has no function called '_secret'"), "_private functions aren't offered");
		Expect(Contains(D, "'+' needs two numbers, but got Entity and int"), "the result's type comes from the other script");
		Expect(Contains(D, "'rung' isn't one of this script's events - did you mean 'rang'?"), "emit only fires declared events");
		Expect(Contains(D, "rang's 'times' is an int, so it can't hold a string"), "emit checks the values' types");
		Expect(Contains(D, "'door' has no event called 'opend' - did you mean 'opened'?"), "a typo in an event name");
		Expect(Contains(D, "door.opened gives 1 value, but this takes 2"), "a handler can't take more values than the event gives");
		Expect(Contains(D, "'tick' has no values to take"), "the computer's own events have no values");
		Expect(!Contains(D, "me.hit") && !Contains(D, "rang(n)") && !Contains(D, "other.hp"), "me's events: its type's and its own; their values are typed");

		const FSwagTypeInfo Info = []
		{
			TArray<FSwagDiagnostic> Ignored;
			return Swag::Interface(Swag::Parse(R"(
event opened(Entity by, int times)
int count(int a, int b = 2)
    return a + b
void _hidden()
    print 1
async void fade()
    wait 1
fn loose(x)
    return x
)", FSwagDialect(), Ignored));
		}();
		Expect(Info.Functions.Num() == 3 && Info.Events.Num() == 1, "Swag::Interface finds three functions and one event");
		if (Info.Functions.Num() != 3 || Info.Events.Num() != 1) return;
		Expect(Info.Functions.Num() == 3 && Info.Events.Num() == 1 && Info.Events[0].Params.Num() == 2 && Info.Events[0].Params[0].TypeName == "Entity",
			"Swag::Interface lists functions (not _private) and events from the tree alone");
		Expect(Info.Functions[0].RequiredParams == 1 && Info.Functions[0].ReturnType == "int" && Info.Functions[1].bAsync && Info.Functions[2].ReturnType == "any",
			"...with defaults, return types and async");
	}

	// Errors in a called function go back to the caller, with both scripts' lines; the callee keeps running
	{
		FWorld W;
		W.Sources["Door"] = Door;
		W.Sources["Kicker"] = R"(
arg Door door
arg string what = "boom"
on begin
    if what == "boom" then door.boom()
    if what == "forever" then door.forever()
    if what == "slow" then door.slow()
    if what == "struct" then door.makePoint()
    if what == "array" then print "count {door.takes([1, 2, 3])}"
)";
		W.Sources["Bouncer"] = R"(
arg Bouncer partner
fn bounce(Bouncer other, int n)
    return other.bounce(me, n + 1)
on begin
    if partner != null then partner.bounce(me, 0)
)";
		const uint64 D = W.Spawn("Door", "Door");
		for (const char* What : { "boom", "forever", "slow", "struct", "array" })
			W.Spawn(std::string("Kicker ") + What, "Kicker", { FSwagValue::MakeHandle(D), FSwagValue::MakeString(FString(What)) });
		const uint64 B1 = W.Spawn("Bouncer 1", "Bouncer");
		W.Spawn("Bouncer 2", "Bouncer", { FSwagValue::MakeHandle(B1) });
		W.Tick(2);
		W.Dump("errors across scripts");
		Expect(Contains(W.Log, "RUNTIME Can't divide by zero\n    in boom(), line 30 (Door)\n    in when begin, line 5"), "an error inside door.boom() comes back to the caller with both scripts' lines");
		Expect(Contains(W.Log, "forever() ran out of instructions"), "a called function shares the caller's instruction budget");
		Expect(Contains(W.Log, "slow() waited, but a function another script calls has to finish right away"), "a called function can't wait");
		Expect(Contains(W.Log, "Structs can't go from one script to another yet"), "structs don't cross between scripts");
		Expect(Contains(W.Log, "print: count 3"), "an array goes to another script (copied onto its heap)");
		Expect(Contains(W.Log, "Too many scripts calling each other (16 deep)"), "scripts calling each other forever stop at the limit");
		Expect(!W.Things[D].Runner->HasFailed(), "the door keeps running after errors in functions others called");
	}
}

int main()
{
	// 1. North star, low-symbol dialect (agent functions are stand-ins here: Damage is a script function)
	auto R = Run("north star (low-symbol)", R"(
void Damage(target, amount)
    print "damage {target} by {amount}"

auto GetAgentsInRadius(radius)
    return [radius, radius + 1]

Foreach Target in GetAgentsInRadius 100
    Target.Damage 100
)", 5, true);
	Expect(Contains(R, "print: damage 100 by 100") && Contains(R, "print: damage 101 by 100"), "north star low-symbol runs");

	// 2. Same program, C-style dialect
	R = Run("north star (C-style)", R"(
void Damage(target, amount) { print("damage " + target + " by " + amount); }
auto GetAgentsInRadius(radius) { return [radius, radius + 1]; }
targets = GetAgentsInRadius(100);
foreach (target in targets) { Damage(target, 100); }
)", 5, false);
	Expect(Contains(R, "print: damage 100 by 100") && Contains(R, "print: damage 101 by 100"), "north star C-style runs");

	// 3. is / are / declare on first use, interpolation, ++, +=, ternary, ints vs floats
	R = Run("assignment and values", R"(
count is 0
Colors are "red", "green", "blue"
foreach c in Colors do count++
count += 10
half = count / 2
ratio = count / 2.0
label is count > 10 ? "big" : "small"
print "count={count} half={half} ratio={ratio} {label} first={Colors[0]} n={Colors.count}"
if count is 13 then print "is compares"
if count is not 12 then print "is not works"
)");
	Expect(Contains(R, "print: count=13 half=6 ratio=6.5 big first=red n=3"), "values and interpolation");
	Expect(Contains(R, "print: is compares") && Contains(R, "print: is not works"), "is comparisons");

	// 4. Indentation blocks, else, while, one-liners, (cond) stmt
	R = Run("control flow", R"(
i is 0
while i < 3
    if i is 1
        print "one"
    else if i is 2 then print "two"
    else
        print "zero"
    i++
if (i == 3) print "paren one-liner"
if i > 100 then print "no" else print "else one-liner"
)");
	Expect(Contains(R, "print: zero") && Contains(R, "print: one") && Contains(R, "print: two"), "if/else chain in while");
	Expect(Contains(R, "print: paren one-liner") && Contains(R, "print: else one-liner"), "one-liners");

	// 5. Devices: calls without parens, dot-call sugar on builtins, when + await, find, isValid, ?. ??
	R = Run("devices and events", R"(
when lamp.toggled
    print "lamp is now {lamp.isOn}"

lamp.toggle
lamp.setLevel 0.5
print lamp.isValid
desk is find "desk lamp"
print desk?.isOn ?? "no desk lamp"
if lamp desk2 = find("lamp") then print "found {desk2}"
await lamp.toggled
print "never reached until another toggle"
)", 6);
	Expect(Contains(R, "lamp.toggle()") && Contains(R, "lamp.setlevel(0.5)"), "device calls without parens");
	Expect(Contains(R, "print: true") && Contains(R, "print: no desk lamp") && Contains(R, "print: found lamp"), "find / isValid / ?. ?? / bind-if");
	Expect(Contains(R, "print: lamp is now true"), "when handler fires");
	Expect(!Contains(R, "print: never reached"), "await pauses");

	// 6. Functions: typed, defaults, recursion, return checks, me
	R = Run("functions", R"(
int fact(int n)
    if n <= 1 then return 1
    return n * fact(n - 1)

void greet(name, string punct = "!")
    print "hi {name}{punct}"

print fact(10)
greet "you"
greet("there", "?")
print "cast by {me}"
)", 3, false, FSwagRunInputs{ {}, FSwagValue::MakeDevice(FName("lamp")) });
	Expect(Contains(R, "print: 3628800"), "recursion");
	Expect(Contains(R, "print: hi you!") && Contains(R, "print: hi there?"), "defaults");
	Expect(Contains(R, "print: cast by lamp"), "me is set by whoever starts the program (a .spell cast)");

	// 7. Enums
	R = Run("enums", R"(
enum Mode {Off, Low, High}
mode is Mode.Low
if mode is Mode.Low then print "mode {mode}"
)");
	Expect(Contains(R, "print: mode Mode.Low"), "enums");

	// 8. Compile errors with friendly messages
	R = Run("compile errors", R"(
lmap.toggle
lamp.toggel
count is count + 1
x is 3
y is x -1
int f()
    if x > 1 then return 2
)");
	Expect(Contains(R, "did you mean 'lamp'"), "unknown device suggestion");
	Expect(Contains(R, "did you mean 'toggle'"), "unknown method suggestion");
	Expect(Contains(R, "used before it's given a value"), "use before value");
	Expect(Contains(R, "put spaces on both sides"), "f -1 hint");
	Expect(Contains(R, "can reach its end without a return"), "missing return");

	// 9. Syntax errors
	R = Run("syntax errors", R"(
if count > 3
print "not indented"
foo(1, 2
    extra indent
x is "unclosed
)");
	Expect(Contains(R, "Expected the body"), "missing body");
	Expect(Contains(R, "missing its closing quote"), "unclosed string");

	// 10. Runtime errors stop the program with a call stack
	R = Run("runtime errors", R"(
void inner(x)
    print 10 / x
void outer()
    inner 0
outer
print "not reached"
)");
	Expect(Contains(R, "Can't divide by zero") && Contains(R, "called from outer()"), "runtime error with stack");
	Expect(!Contains(R, "print: not reached"), "program stops on error");

	R = Run("bools only in conditions", R"(
count is 3
if count then print "no"
)");
	Expect(Contains(R, "compare it, like: x > 0"), "non-bool condition error");

	// 11. Warnings: unused variable (typo), shadowing
	R = Run("warnings", R"(
total is 0
foreach n in [1, 2, 3]
    totl is total + n
    int total = 5
print total
)");
	Expect(Contains(R, "warning") && Contains(R, "'totl' is set but never used"), "unused warning");
	Expect(Contains(R, "hides another variable"), "shadow warning");

	// 12. Memory: garbage gets collected; real leaks hit the RAM limit
	R = Run("garbage collection", R"(
i is 0
while i < 500
    temp is [i, i, i]
    i++
print "survived {i}"
)", 40);
	Expect(Contains(R, "print: survived 500"), "GC frees temporary arrays");

	R = Run("out of memory", R"(
keep are [0], [0]
while true
    keep.add [1, 2, 3]
)", 40);
	Expect(Contains(R, "Out of memory"), "RAM limit");

	// 13. Infinite loop doesn't freeze: budget per tick
	R = Run("budget", R"(
n is 0
while true
    n++
)", 3);
	Expect(R.empty() || !Contains(R, "RUNTIME"), "infinite loop runs within budget");

	// 14. Braces and indentation mixed
	R = Run("mixed blocks", R"(
void check(v) {
    if v > 1
        print "big {v}"
    else { print "small {v}"; }
}
check 5; check 0
)");
	Expect(Contains(R, "print: big 5") && Contains(R, "print: small 0"), "mixed braces and indentation");


	// 15. Edge cases
	R = Run("edge cases", R"(
/* a block comment
   over two lines */
xs are 1, 2, 3   // trailing comment
xs[0] = 5; xs[1] += 2
print xs
if (lamp l = find("lamp")) print "paren bind {l}"
if lamp k = find("nope")
    print "no"
else
    print "bind else"
async void fade(float seconds = 1.5)
    wait 500ms
    print "faded after {seconds}"
fade
foreach (int n in [7, 8]) { print n; }
n2 is 0
while (n2 < 2) { n2++; }
print "n2={n2}"
)", 6);
	Expect(Contains(R, "print: [5, 4, 3]"), "index assignment");
	Expect(Contains(R, "print: paren bind lamp") && Contains(R, "print: bind else"), "bind-if forms");
	Expect(Contains(R, "print: faded after 1.5"), "async + duration + default");
	Expect(Contains(R, "print: 7") && Contains(R, "print: 8") && Contains(R, "print: n2=2"), "C-style loops");

	R = Run("two args need parens", R"(
void Damage(t, a)
    print t
Damage "x", 100
)");
	Expect(Contains(R, "Two or more arguments need parentheses"), "two-arg rule");

	R = Run("unwrap null", R"(
missing is find("nope")
print missing!
)");
	Expect(Contains(R, "This value is null, so ! can't unwrap it"), "unwrap error");

	R = Run("void returns value", R"(
void f()
    return 3
f
)");
	Expect(Contains(R, "void function can't return a value"), "void return check");


	R = Run("readme", R"(
count is 0
float level = 0.5
count++; count += 2
if count is 3 then print "three"
colors are "red", "green"
colors.add "blue"
print colors.count
enum Mode {Off, Low, High}
mode is Mode.Low
int plus(int a, int b = 1)
    return a + b
auto twice(x)
    return x * 2
print plus(twice 2)
when lamp.toggled
    count++
    print "lamp toggled {count} times"
lamp.toggle
lamp.setlevel random(1, 8)
print "{mode} {level}"
)", 4);
	Expect(Contains(R, "print: three") && Contains(R, "print: 3") && Contains(R, "print: 5") && Contains(R, "lamp toggled 4 times") && Contains(R, "Mode.Low 0.5"), "readme snippet");


	R = Run("sample file", R"(
// Copy to <Project>/Scripts/test.swag
print "hello from SwagScript"
count is 0
colors are "red", "green", "blue"
foreach c in colors
    count++
    print "{count}: {c}"
int plus(int a, int b = 1)
    return a + b
print "plus 2 = {plus 2}"
wait 1s
print "one second later"
)", 100);
	Expect(Contains(R, "print: one second later") && Contains(R, "print: plus 2 = 3"), "sample file");


	{
		printf("== paths\n");
		struct { const char* In; const char* Out; } Ok[] = {
			{"test.swag", "/test.swag"}, {"/a//b/./c/../d", "/a/b/d"}, {"", "/"}, {"lib/../x.swag", "/x.swag"}, {"/", "/"},
		};
		for (auto& C : Ok)
		{
			FString Out, Err;
			const bool b = SwagPath::Normalize(FStringView(C.In), Out, &Err);
			Expect(b && Out == FString(C.Out), C.In);
		}
		const char* Bad[] = { "..", "/../etc", "a/../../x", "C:/Windows", "a\\b", "nul", "lib/CON.swag", "com1", "x.", "x ", "a*b", "a\nb" };
		for (const char* In : Bad)
		{
			FString Out, Err;
			const bool b = SwagPath::Normalize(FStringView(In), Out, &Err);
			Expect(!b && !Err.IsEmpty(), In);
			if (!b) printf("  %-12s -> %s\n", In, *Err);
		}
	}


	R = Run("braces everywhere", R"(
int plus(int a, int b = 1) {
    return a + b
}
void greet(name) { print "hi {name}" }
count is 0
if count == 0 {
    print "zero"
} else if count == 1 {
    print "one"
}
else {
    print "many"
}
while (count < 2) { count++; }
foreach c in ["a", "b"] {
    greet c
}
when lamp.toggled { print "click" }
enum Mood { Calm, Busy }
lamp.toggle
)", 5, false);
	Expect(Contains(R, "print: zero") && Contains(R, "print: hi a") && Contains(R, "print: hi b") && Contains(R, "print: click") && !Contains(R, "error"), "braces everywhere");


	R = Run("device properties", R"(
lamp.level = 3
lamp.level += 2
print "level {lamp.level}"
l is find("lamp")
l.level = 7
print "via variable {l.level}"
)", 3);
	Expect(Contains(R, "lamp.setlevel(3)") && Contains(R, "lamp.setlevel(5)") && Contains(R, "print: level 5") && Contains(R, "print: via variable 7"), "device properties");

	R = Run("bad properties", R"(
lamp.color = "red"
door.open += 1
)");
	Expect(Contains(R, "no property 'color' you can set") && Contains(R, "no property 'open' you can set"), "property errors");


	R = Run("begin and tick", R"(
frames is 0
print "main first"
on begin
    print "begin, frames={frames}"
when tick
    frames++
    if frames <= 2 then print "tick {frames} dt={deltaTime}"
when Tick {
    if frames == 3 { print "braces tick" }
}
)", 4);
	Expect(Contains(R, "print: main first") && Contains(R, "print: begin, frames=0") && Contains(R, "print: tick 1 dt=0.5")
		&& Contains(R, "print: tick 2 dt=0.5") && Contains(R, "print: braces tick") && !Contains(R, "tick 3 dt"), "begin + tick order");
	{
		size_t Main = 0, Begin = 0, Tick1 = 0;
		for (size_t i = 0; i < R.size(); ++i)
		{
			if (R[i] == "print: main first") Main = i;
			if (R[i].find("print: begin") == 0) Begin = i;
			if (R[i].find("print: tick 1") == 0) Tick1 = i;
		}
		Expect(Main < Begin && Begin < Tick1, "main, then begin, then tick");
	}

	// Index of the first log line starting with Prefix, or -1.
	auto LineOf = [](const std::vector<std::string>& Lines, const std::string& Prefix)
	{
		for (size_t i = 0; i < Lines.size(); ++i) if (Lines[i].rfind(Prefix, 0) == 0) return (int)i;
		return -1;
	};

	R = Run("begin waits for long top-level code", R"(
n is 0
while n < 300
    n++
print "top done"
on begin
    print "begin, n = {n}"
when tick
    print "tick"
)", 4);
	// 300 loop steps don't fit one frame's 2000-instruction budget: begin must still see the finished loop
	Expect(Contains(R, "print: begin, n = 300") && LineOf(R, "print: top done") < LineOf(R, "print: begin")
		&& LineOf(R, "print: begin") < LineOf(R, "print: tick"), "begin after slow top-level, tick after begin");

	R = Run("top-level loop that never ends", R"(
while true
    wait 1s
on begin
    print "begin"
when tick
    print "tick"
)", 3);
	Expect(Contains(R, "warning line 2:1  This loop never ends, so the begin handler on line 4 never starts") && !Contains(R, "print: begin"), "endless top-level loop: warned, begin waits");
	R = Run("top-level loop with a break", R"(
while true
    break
on begin
    print "begin"
)", 2);
	Expect(!Contains(R, "never ends") && Contains(R, "print: begin"), "a loop with break is fine");

	R = Run("top-level wait delays begin", R"(
print "top start"
wait 1s
print "top end"
on begin
    print "begin"
)", 5);
	Expect(LineOf(R, "print: top end") >= 0 && LineOf(R, "print: top end") < LineOf(R, "print: begin"), "begin after a top-level wait");

	R = Run("resumed fibers before tick handlers", R"(
on begin
    await tick
    print "resumed"
when tick
    print "tick"
)", 2);
	Expect(LineOf(R, "print: resumed") >= 0 && LineOf(R, "print: resumed") < LineOf(R, "print: tick"), "await tick resumes before when tick runs");

	R = Run("slow tick isn't stacked", R"(
starts is 0
when tick
    starts++
    print "tick start {starts}"
    wait 1s
)", 6);
	// ticks at 0.5s: frames 2..6 would start 5 handlers if stacked; one at a time it's about every 3 frames
	Expect(Contains(R, "print: tick start 1") && Contains(R, "print: tick start 2") && !Contains(R, "print: tick start 3"), "tick not stacked");

	R = Run("await tick", R"(
on begin
    print "a"
    await tick
    print "b"
    await tick
    print "c"
)", 2);
	Expect(Contains(R, "print: a") && Contains(R, "print: b") && !Contains(R, "print: c"), "await tick = next frame");

	R = Run("bad system events", R"(
when tik
    print "x"
await begin
)");
	Expect(Contains(R, "'tik' isn't an event - did you mean 'tick'? (built-in") && Contains(R, "You can't await 'begin'"), "system event errors");


	R = Run("math", R"(
print(abs(-3), abs(-2.5), min(4, 2, 9), max(1, 2.5), min([5, 3, 8]), max([1, 7]))
print(clamp(15, 0, 10), clamp(-1, 0, 10), clamp(0.5, 0, 1))
print(round(2.5), round(-2.5), round(2.4), floor(2.9), floor(-2.1), ceil(2.1), round(7))
print(sqrt(16), pow(2, 10), pow(2, -1), pow(2.0, 0.5), lerp(0, 10, 0.25))
x is -4
print abs(x)
print (abs -3)
level is 3
level = clamp(level + 10, 0, 5)
print "level {level} {round 2.6}"
)");
	Expect(Contains(R, "print: 3 2.5 2 2.5 3 7"), "abs/min/max");
	Expect(Contains(R, "print: 10 0 0.5"), "clamp");
	Expect(Contains(R, "print: 3 -3 2 2 -3 3 7"), "round/floor/ceil");
	Expect(Contains(R, "print: 4.0 1024 0.5 1.414214 2.5"), "sqrt/pow/lerp");
	Expect(Contains(R, "print: 4") && Contains(R, "print: 3"), "paren-less abs");
	Expect(Contains(R, "print: level 5 3"), "clamp in expression, round in interpolation");

	R = Run("math errors", R"(print sqrt(-1))");
	Expect(Contains(R, "sqrt can't take a negative number (got -1)"), "sqrt negative");
	R = Run("math errors 2", R"(print clamp(1, 10, 0))");
	Expect(Contains(R, "clamp's low limit (10) is above its high limit (0)"), "clamp limits");
	R = Run("math errors 3", R"(print min([]))");
	Expect(Contains(R, "min of an empty list has no answer"), "min empty");
	R = Run("math errors 4", R"(print max("a", 2))");
	Expect(Contains(R, "max needs numbers, but got a string"), "max string");
	R = Run("math errors 5", R"(print round(pow(10.0, 300)))");
	Expect(Contains(R, "too big to be an int"), "round overflow");


	// ---- import / include ----
	Disk.Files["/lib/blink.swag"] = R"(
// a library book
enum Speed {Slow, Fast}
void flash(light, times = 2)
    foreach i in [1, 2, 3]
        if i <= times
            light.toggle
            _pause Speed.Fast
void _pause(Speed s)
    wait (s == Speed.Fast ? 100ms : 1s)
int double(n)
    return n * 2
)";
	Disk.Files["/helpers.swag"] = R"(
include "lib/blink"
int quad(n) { return double(double(n)) }
)";
	R = Run("import and include", R"(
import lib.blink
import lib.blink as b
include "helpers.swag"
blink.flash(lamp, 1)
b.flash lamp
print(blink.double(4), quad(3))
print blink.Speed.Slow
)", 6);
	Expect(Contains(R, "print: 8 12") && Contains(R, "print: Speed.Slow") && !Contains(R, "error"), "import, alias, include, enums");
	{
		int Toggles = 0;
		for (auto& L : R) if (L == "lamp.toggle()") ++Toggles;
		Expect(Toggles == 3, "flash toggled 1 + 2 times");
	}

	R = Run("library rules: private, missing, unknown", R"(
import lib.blink
blink._pause(1)
blink.flahs(lamp)
import lib.nope
flash(lamp)
)");
	Expect(Contains(R, "'_pause' is private to /lib/blink.swag"), "private");
	Expect(Contains(R, "/lib/blink.swag has no function called 'flahs' - did you mean 'flash'?"), "did you mean in library");
	Expect(Contains(R, "Can't find the library lib/nope (looked for /lib/nope.swag and /lib/lib/nope.swag)"), "missing library");
	Expect(Contains(R, "I don't know a function called 'flash'"), "import keeps names prefixed");

	Disk.Files["/bad.swag"] = R"(
count is 0
void hit()
    lamp.toggle
arg int x = 1
when tick
    print "y"
)";
	R = Run("what libraries can't do", R"(include "bad")");
	Expect(Contains(R, "error line 1:1  In /bad.swag line 2: Libraries only hold functions, structs and enums"), "no top-level code (reported at the include line)");
	Expect(Contains(R, "In /bad.swag line 4: Libraries can't use devices by name - take 'lamp' as a parameter"), "no devices by name");
	Expect(Contains(R, "In /bad.swag line 5: Libraries only hold functions"), "no args in libraries");
	Expect(Contains(R, "In /bad.swag line 6: Libraries can't have when handlers"), "no handlers");

	Disk.Files["/a.swag"] = "import b\nvoid fa() {}\n";
	Disk.Files["/b.swag"] = "import a\nvoid fb() {}\n";
	R = Run("circular", R"(import a)");
	Expect(Contains(R, "Circular import: /a.swag -> /b.swag -> /a.swag"), "circular chain");

	Disk.Files["/c1.swag"] = "void same() {}\n";
	Disk.Files["/c2.swag"] = "void same() {}\n";
	R = Run("clashes", R"(
include "c1"
include "c2"
void same() {}
)");
	Expect(Contains(R, "'same' is in both /c1.swag and /c2.swag"), "include clash");
	Expect(Contains(R, "There's already a function called 'same' (from /c1.swag)"), "own function vs include");

	Disk.Files["/broken.swag"] = "void f(\n";
	R = Run("syntax error in library", R"(import broken)");
	Expect(Contains(R, "In /broken.swag line"), "library syntax error at import line");

	Disk.Files["/lib/runtime.swag"] = "void boom(list)\n    print list[5]\n";
	R = Run("runtime error in library", R"(
import lib.runtime
runtime.boom([1])
)");
	Expect(Contains(R, "in boom() in /lib/runtime.swag, line 2"), "runtime trace names the library");


	// ---- structs ----
	R = Run("structs", R"(
enum Mood {Calm, Busy}
struct Plant
    string name
    float water = 1.0
    Mood mood = Mood.Calm
    int[] leaves
    auto note

struct Point { int x; int y }

void dry(Plant p)
    p.water -= 0.25

int tally(Plant p)          // a dot-call function: no field with this name
    return 99

fern is Plant("fern")
print fern
fern.dry
fern.dry
print fern.water
fern.leaves.add 3
fern.mood = Mood.Busy
print fern
other is fern
other.name = "shared"
print fern.name
c is copy(fern)
c.name = "copied"
print fern.name
print(Point(1, 2) == Point(1, 2), Point(1, 2) == Point(2, 1))
p is Point()
p.x += 5
print p
print fern.tally
)");
	Expect(Contains(R, "print: Plant(name: fern, water: 1.0, mood: Mood.Calm, leaves: [], note: null)"), "construct with defaults");
	Expect(Contains(R, "print: 0.5"), "dot-call method + field write");
	Expect(Contains(R, "print: Plant(name: fern, water: 0.5, mood: Mood.Busy, leaves: [3], note: null)"), "field array + enum field");
	Expect(Contains(R, "print: shared"), "structs are shared");
	Expect(Contains(R, "print: shared") && !Contains(R, "print: copied"), "copy is separate");
	Expect(Contains(R, "print: true false"), "== compares fields");
	Expect(Contains(R, "print: Point(x: 5, y: 0)"), "compound field assign");
	Expect(Contains(R, "print: 99"), "function wins when struct has no such field");

	R = Run("struct field beats function", R"(
struct Box { int count = 7 }
b is Box()
print b.count
)");
	Expect(Contains(R, "print: 7"), "field named like builtin count");

	R = Run("struct errors", R"(
struct Point { int x; int y; int x }
struct Thing { a = [1, 2] }
void Point() {}
p is Point(1, 2, 3)
)");
	Expect(Contains(R, "Point has two fields called 'x'"), "duplicate field");
	Expect(Contains(R, "There's already a struct called 'Point'"), "struct vs function clash");
	Expect(Contains(R, "Point has 3 fields, but got 3 values") || Contains(R, "error"), "too many values");

	R = Run("struct runtime errors", R"(
struct Point { int x; int y }
p is Point(1, 2)
p.z = 3
)");
	Expect(Contains(R, "Point has no field 'z'") && Contains(R, "(its fields: x, y)"), "no adding fields");
	R = Run("struct typo", R"(
struct Plant { string name }
p is Plant("a")
print p.nmae
)");
	Expect(Contains(R, "Plant has no field 'nmae' - did you mean 'name'?"), "field did-you-mean");

	Disk.Files["/lib/garden.swag"] = R"(
struct Plant
    string name
    float water = 1.0
struct _Secret { int x }
void water(Plant p)
    p.water = 1.0
)";
	R = Run("structs in libraries", R"(
import lib.garden
include "lib/garden"
a is garden.Plant("ivy", 0.2)
a.water
b is Plant("moss")
print(a, b)
x is garden._Secret(1)
)");
	Expect(Contains(R, "'_Secret' is private to /lib/garden.swag"), "private struct");


	R = Run("struct fresh arrays and GC", R"(
struct Bag { int[] items }
a is Bag()
b is Bag()
a.items.add 1
print b.items
foreach i in [1, 2, 3, 4, 5, 6, 7, 8, 9, 10]
    foreach j in [1, 2, 3, 4, 5, 6, 7, 8, 9, 10]
        tmp is Bag()
print "survived"
)", 40);
	Expect(Contains(R, "print: []") && Contains(R, "print: survived") && !Contains(R, "Out of memory"), "own [] per struct; garbage collected");


	Disk.Files["/lib/g1.swag"] = "struct Plant { float water = 1.0 }\nvoid dry(Plant p, float a = 0.5) { p.water -= a }\n";
	Disk.Files["/lib/g2.swag"] = "void dry(x) {}\n";
	R = Run("dot-call into imported libraries", R"(
import lib.g1
p is g1.Plant()
p.dry
p.dry 0.25
print p.water
)");
	Expect(Contains(R, "print: 0.25"), "plant.dry finds g1.dry");
	R = Run("ambiguous imported dot-call", R"(
import lib.g1
import lib.g2
p is g1.Plant()
p.dry
)");
	Expect(Contains(R, "'dry' is in both /lib/g1.swag and /lib/g2.swag"), "ambiguous dot-call is an error");


	R = Run("repeat", R"(
n is 0
repeat 3
    n++
repeat 2 do n += 10
repeat (2) { n += 100; }
repeat 0
    n = -1
times is 4
repeat times * 2
    n++
print n
repeat 2
    repeat 3
        n++
print n
)");
	Expect(Contains(R, "print: 231") && Contains(R, "print: 237"), "repeat");

	R = Run("break and continue", R"(
found is -1
foreach x in [5, 8, 13, 21]
    doubled is x * 2          // a local in the body: break/continue must drop it
    if x == 13
        found = x
        break
print "found {found}"

odds is []
foreach n in [1, 2, 3, 4, 5, 6]
    if n % 2 == 0 then continue
    odds.add n
print odds

i is 0
total is 0
while i < 10
    i++
    if i == 3 then continue
    if i > 5 then break
    total += i
print "i={i} total={total}"

hits is 0
repeat 100
    hits++
    if hits == 4 { break; }
print "hits {hits}"

pairs is 0
foreach a in [1, 2, 3]
    foreach b in [1, 2, 3]
        if b > a then break          // only leaves the inner loop
        pairs++
print "pairs {pairs}"

left is 0
repeat 5
    left++
    if left < 3 do continue
    print "round {left}"
)");
	Expect(Contains(R, "print: found 13"), "break out of foreach");
	Expect(Contains(R, "print: [1, 3, 5]"), "continue in foreach");
	Expect(Contains(R, "print: i=6 total=12"), "break/continue in while");
	Expect(Contains(R, "print: hits 4"), "break out of repeat");
	Expect(Contains(R, "print: pairs 6"), "break only leaves the inner loop");
	Expect(Contains(R, "print: round 3") && Contains(R, "print: round 5") && !Contains(R, "print: round 2"), "continue in repeat");

	R = Run("break outside a loop", R"(
break
void f()
    continue
foreach x in [1]
    when tick
        break
)");
	Expect(Contains(R, "break only works inside a loop"), "break outside loop");
	Expect(Contains(R, "continue only works inside a loop"), "continue in a function, not in a loop");

	R = Run("break inside a function called from a loop", R"(
void stop()
    break
foreach x in [1, 2]
    stop
)");
	Expect(Contains(R, "break only works inside a loop"), "break can't cross a function call");
	R = Run("repeat until", R"(
n is 0
repeat until n >= 3
    n++
repeat until true
    n = -100          // never runs: checked first
repeat until false
    n++
    if n == 10 then break
print n
)");
	Expect(Contains(R, "print: 10"), "repeat until");

	// ---- colors ----
	R = Run("colors", R"(
print red
print rgb(255, 120, 0)
print rgb(300, -5, 0)
print rgb(0, 0, 255, 128)
print lerp(black, white, 0.5)
print(hsv(120, 1, 1) == green, red == rgb(255, 0, 0), red == blue)
color unset
print unset
print "lamp is {warmWhite}"
void paint(c = orange)
    print c
paint
struct Bulb { color tint }
print Bulb()
)");
	Expect(Contains(R, "print: red") && Contains(R, "print: rgb(255, 120, 0)") && Contains(R, "print: rgb(0, 0, 255, 128)"), "names, rgb, clamping, alpha");
	Expect(Contains(R, "print: gray") && Contains(R, "print: true true false"), "color lerp, hsv, ==");
	Expect(Contains(R, "print: black") && Contains(R, "print: lamp is warmwhite") && Contains(R, "print: orange") && Contains(R, "print: Bulb(tint: black)"), "color defaults and printing");

	R = Run("color typo", R"(print rde)");
	Expect(Contains(R, "did you mean 'red'"), "color did-you-mean");
	R = Run("variable hides a color", R"(
red is 3
print red
)");
	Expect(Contains(R, "'red' is also a color") && Contains(R, "print: 3"), "variable hides color, with a warning");
	R = Run("lerp of mixed types", R"(print lerp(red, 1, 0.5))");
	Expect(Contains(R, "lerp needs two numbers or two colors"), "lerp mixed");
	{
		FSwagValue V;
		Expect(SwagColor::FromText(FStringView("#ff7800"), V) && V.ToString() == FString("rgb(255, 120, 0)"), "hex color");
		Expect(SwagColor::FromText(FStringView("#0000FF80"), V) && V.ToString() == FString("rgb(0, 0, 255, 128)"), "hex with alpha");
		Expect(!SwagColor::FromText(FStringView("#12345"), V) && SwagColor::FromText(FStringView("Red"), V), "bad hex fails, names ignore case");
	}

	// ---- optimizer: fused instructions keep the general behaviour ---------------
	R = Run("fused ops: slow paths", R"(
s is "a"
s += 1
f is 1.5
f++
f -= 2
n is 0
while n != 3
    n++
if s == "a1" then print "eq {f} {n}"
big is 9223372036854775807
big++
print big
)");
	Expect(Contains(R, "print: eq 0.5 3") && Contains(R, "print: -9223372036854775808"), "x++ on strings and floats, != loops, int wrap-around");
	R = Run("fused compare error", "x is \"q\"\nif x < 3 then print \"no\"");
	Expect(Contains(R, "'<' needs two numbers, but got string and int"), "a fused comparison still explains bad types");
	R = Run("fused decrement error", "b is true\nb -= 1");
	Expect(Contains(R, "'-' needs two numbers"), "x -= 1 on a bool says '-'");

	// ---- register VM: values written straight into a variable, calls, recursion --
	R = Run("registers: in-place assignment", R"(
void f()
    x is true
    y is false
    x = y and x
    print "and {x}"
    z is null
    z = z ?? 7
    print "coalesce {z}"
    a is 3
    a = 10 - a
    print "sub {a}"
    arr are 4, 5, 6
    i is 2
    i = arr[i]
    print "index {i}"
    t is 1
    t = t > 0 ? t + 1 : t
    print "ternary {t}"
f()
)", 2);
	Expect(Contains(R, "print: and false") && Contains(R, "print: coalesce 7") && Contains(R, "print: sub 7")
		&& Contains(R, "print: index 6") && Contains(R, "print: ternary 2"), "a local that's read while it's being written keeps its old value until the end");

	R = Run("registers: calls and recursion", R"(
int fib(int n)
    if n < 2 then return n
    return fib(n - 1) + fib(n - 2)
int plus(int a, int b = 10)
    return a + b
int depth(int n)
    if n == 0 then return 0
    big are n, n, n
    return depth(n - 1) + big[0] - n + 1
print fib(15)
print plus(plus(1, 2), plus(3))
print "nested {plus(fib(5), 1)}!"
print depth(45)
)", 200);
	Expect(Contains(R, "print: 610") && Contains(R, "print: 16") && Contains(R, "print: nested 6!") && Contains(R, "print: 45"),
		"recursion, default args, nested calls, deep frames growing the stack");

	R = Run("registers: wait inside a call", R"(
void slow(int n)
    s is "start {n}"
    wait 1s
    print "{s} done"
slow(3)
print "after"
)", 6);
	Expect(LineOf(R, "print: start 3 done") >= 0 && LineOf(R, "print: start 3 done") < LineOf(R, "print: after"), "a call's registers survive a wait");

	R = Run("registers: loops with break and continue", R"(
total is 0
foreach n in [1, 2, 3, 4, 5, 6]
    if n == 2 then continue
    if n == 5 then break
    total += n
repeat 3
    total += 100
k is 0
repeat until k >= 4
    k++
print "{total} {k}"
)", 2);
	Expect(Contains(R, "print: 308 4"), "foreach, repeat, repeat until, break, continue");

	// ---- static types --------------------------------------------------------
	auto CompileErrors = [](const char* Source)
	{
		FRoom Room;
		FSwagCompileResult C = Swag::Compile(Source, FSwagDialect(), Room);
		std::vector<std::string> Out;
		for (const FSwagDiagnostic& D : C.Diagnostics) if (D.Severity == ESwagSeverity::Error) Out.push_back(D.ToString().S);
		printf("== types: %s\n", Source);
		for (const std::string& L : Out) printf("  %s\n", L.c_str());
		return Out;
	};
	Expect(Contains(CompileErrors("x is 1\nx = \"one\""), "'x' is an int, so it can't hold a string"), "a variable keeps the type it was first given");
	Expect(Contains(CompileErrors("x is 1\nx = 2.5"), "turn it into one with round(), floor() or int()"), "int given a float: a hint");
	Expect(Contains(CompileErrors("x is 1\nx = null"), "'x' is an int, so it can't be null"), "ints can't be null");
	Expect(CompileErrors("s is \"a\"\ns = null\nz is null\nz = 5").empty(), "strings can be null; a variable that starts null takes the next type");
	Expect(Contains(CompileErrors("z is null\nz = 5\nz = \"five\""), "'z' is an int, so it can't hold a string"), "...and then keeps it");
	Expect(Contains(CompileErrors("a are 1, \"two\""), "Every item in an array must be the same type, but this has int and string"), "arrays hold one type");
	Expect(Contains(CompileErrors("a are 1, 2.5"), "write whole numbers as 1.0"), "int and float in one array: a hint");
	Expect(Contains(CompileErrors("if 5 then print 1"), "Conditions must be true or false, but this is an int"), "conditions need a bool");
	Expect(Contains(CompileErrors("x is true ? 1 : \"one\""), "Both sides of ? : must be the same type"), "? : sides agree");
	Expect(Contains(CompileErrors("void f(int n)\n    print n\nf(\"x\")"), "f()'s 'n' is an int, so it can't hold a string"), "typed parameters are checked");
	Expect(Contains(CompileErrors("int f()\n    return \"x\""), "f()'s result is an int, so it can't hold a string"), "typed results are checked");
	Expect(Contains(CompileErrors("struct P\n    int age\np is P(\"old\")"), "P's 'age' is an int, so it can't hold a string"), "struct fields are checked");
	Expect(Contains(CompileErrors("struct P\n    int age\np is P(3)\nprint p.aeg"), "P has no field 'aeg' - did you mean 'age'?"), "unknown fields are caught when compiling");
	Expect(Contains(CompileErrors("n is 3\nn = n + true"), "'+' needs two numbers, but got int and bool"), "operators check their sides");
	Expect(Contains(CompileErrors("a are 1, 2\na.add \"three\""), "Each item of this array is an int, so it can't hold a string"), "add keeps an array to one type");

	R = Run("types: ints become floats where floats go", R"(
f is 1.5
f = 2
void show(float x)
    print "x {x}"
show(4)
struct P
    float w
p is P(3)
print "{f} {p.w}"
)");
	Expect(Contains(R, "print: x 4.0") && Contains(R, "print: 2.0 3.0"), "1 stored in a float is 1.0");

	R = Run("types: checked where the compiler can't see", R"(
n is 0
void set(v)
    n = v
set(5)
print n
set("five")
)");
	Expect(Contains(R, "print: 5") && Contains(R, "'n' must be an int, but this is a string"), "an untyped value going into an int variable is checked when it runs");

	{
		FRoom Room;
		FSwagCompileResult C = Swag::Compile("void f()\n    n is 0\n    t is 0.5\n    while n < 10\n        n = n * 2 + 1\n        t = t * 2.0\nf()", FSwagDialect(), Room);
		const std::string Code = C.Program ? Swag::Disassemble(*C.Program).S : std::string();
		Expect(Code.find("LtJumpII") != std::string::npos && Code.find("MulII") != std::string::npos && Code.find("AddII") != std::string::npos
			&& Code.find("MulFF") != std::string::npos, "certain ints and floats get the unchecked instructions");
	}

	// ---- debugging: active lines and line stepping ------------------------------
	{
		printf("== active lines and stepping\n");
		FRoom Room;
		auto Lines = [](const FSwagRunner& Runner)
		{
			TArray<FSwagFiberLine> L;
			Runner.GetActiveLines(L);
			std::string Out;
			for (const FSwagFiberLine& F : L) Out += std::to_string(F.Line) + (F.bWaiting ? "w" : "") + (F.bMain ? "m" : "h") + " ";
			return Out;
		};

		FSwagCompileResult C = Swag::Compile("x is 0\nwait 1s\nprint \"after {x}\"", FSwagDialect(), Room, &Disk, FString("/main.swag"));
		FSwagRunner Waiter(C.Program.ToSharedRef());
		Waiter.Tick(0.5, 2000, Room);
		Expect(Lines(Waiter) == "2wm ", "a waiting fiber shows the wait's own line: " + Lines(Waiter));

		C = Swag::Compile("a is 1\nb is 2\nprint \"{a + b}\"\non begin\n    print \"begin\"", FSwagDialect(), Room, &Disk, FString("/main.swag"));
		FSwagRunner Stepper(C.Program.ToSharedRef());
		Stepper.SetStepLines(true);
		Stepper.Tick(0.1, 2000, Room);
		const std::string After1 = Lines(Stepper);
		Stepper.Tick(0.1, 2000, Room);
		const std::string After2 = Lines(Stepper);
		const bool bNothingYet = Room.Log.empty();
		for (int i = 0; i < 4; ++i) Stepper.Tick(0.1, 2000, Room);
		Expect(After1 == "2m " && After2 == "3m " && bNothingYet, "stepping runs one line per tick: " + After1 + "/ " + After2);
		Expect(Contains(Room.Log, "print: 3") && Contains(Room.Log, "print: begin") && Lines(Stepper).empty(), "stepping still finishes, begin included");
	}

	// ---- native devices: the binding table for engines without reflection ------
	{
		printf("== native devices\n");
		using EType = FSwagValue::EType;
		struct FNativeRoom : ISwagHost
		{
			FSwagNativeDevices Devices;
			std::vector<std::string> Log;
			double Power = 1.0;
			bool CallMethod(FName D, FName M, TConstArrayView<FSwagValue> Args, FSwagValue& Out, FString& Err) override { return Devices.Call(D, M, Args, Out, Err); }
			bool IsDeviceAlive(FName D) const override { return Devices.HasDevice(D); }
			void Print(const FString& Text) override { Log.push_back("print: " + Text.S); printf("  print: %s\n", Text.S.c_str()); }
			void RuntimeError(const FSwagDiagnostic& E) override { Log.push_back("RUNTIME " + E.Message.S); printf("  RUNTIME %s\n", E.Message.S.c_str()); }
		} Room;

		Expect(Room.Devices.AddDevice(FName("lamp")) && !Room.Devices.AddDevice(FName("Lamp")), "device names are unique, ignoring case");
		FSwagFunctionInfo Set;
		Set.Name = FName("setPower");
		Set.Params.Add(SwagBindings::Param("power", EType::Float));
		Room.Devices.AddFunction(FName("lamp"), Set, [&Room](TConstArrayView<FSwagValue> Args, FSwagValue&, FString&) { Room.Power = Args[0].F; return true; });
		FSwagFunctionInfo Get;
		Get.Name = FName("getPower");
		Get.ReturnType = TEXT("float");
		Room.Devices.AddFunction(FName("lamp"), Get, [&Room](TConstArrayView<FSwagValue>, FSwagValue& Out, FString&) { Out = FSwagValue::MakeFloat(Room.Power); return true; });

		FSwagFunctionInfo Info;
		Expect(Room.Devices.DescribeMethod(FName("lamp"), FName("SETPOWER"), Info) && Info.Params.Num() == 1 && Info.Params[0].TypeName == FString("float"), "describe a native function");

		FSwagCompileResult Typo = Swag::Compile("lamp.setPowr(2)", FSwagDialect(), Room.Devices);
		Expect(Typo.HasErrors() && Contains({ Typo.Diagnostics[0].ToString().S }, "did you mean 'setPower'"), "the compiler checks scripts against the table");

		FSwagCompileResult Bad = Swag::Compile("lamp.setPower(\"bright\")", FSwagDialect(), Room.Devices);
		Expect(Bad.HasErrors() && Contains({ Bad.Diagnostics[0].ToString().S }, "setPower's 'power' is a float, so it can't hold a string"),
			"the compiler checks argument types against the table: " + (Bad.Diagnostics.Num() ? Bad.Diagnostics[0].ToString().S : std::string()));

		FSwagCompileResult C = Swag::Compile("lamp.setPower(2)\nprint lamp.power\nvoid set(x)\n    lamp.setPower(x)\nset(\"dim\")", FSwagDialect(), Room.Devices);
		Expect(!C.HasErrors(), "compiles against native devices");
		if (C.Program)
		{
			FSwagRunner Runner(C.Program.ToSharedRef());
			Runner.Tick(0.1, 2000, Room);
			Expect(Contains(Room.Log, "print: 2.0") && Room.Power == 2.0, "an int goes where a float is wanted; lamp.power reads getPower()");
			Expect(Contains(Room.Log, "'power' needs a float, but got"), "through an untyped parameter, wrong types are caught when it runs");
		}
	}

	// ---- args ----------------------------------------------------------------
	const char* ArgSource = R"(
arg int brightness = 3
arg mood = "calm"
arg float speed = 1
arg bool loud = false
arg color tint = red
void show()
    print "b {brightness} m {mood} s {speed} l {loud} t {tint}"
show()
)";
	R = Run("args: defaults", ArgSource, 2);
	Expect(Contains(R, "print: b 3 m calm s 1") && Contains(R, "l false t red"), "args fall back to their defaults");
	{
		FRoom Room;
		FSwagCompileResult C = Swag::Compile(ArgSource, FSwagDialect(), Room, &Disk, FString("/main.swag"));
		Expect(C.Program.IsValid() && C.Program->Args.Num() == 5, "five args declared");
		if (C.Program)
		{
			const FSwagProgram& Prog = *C.Program.operator->();
			Expect(SwagArgs::Usage(Prog) == FString("brightness: int = 3, mood: string = \"calm\", speed: float = 1.0, loud: bool = false, tint: color = red"), "usage text: " + SwagArgs::Usage(Prog).S);

			auto Bind = [&Prog](std::vector<const char*> Words, TArray<FSwagValue>& Out, FString& Err)
			{
				TArray<FString> W;
				for (const char* Word : Words) W.Add(FString(Word));
				return SwagArgs::Bind(Prog, TConstArrayView<FString>(W.GetData(), W.Num()), Out, Err);
			};
			TArray<FSwagValue> Values;
			FString Err;
			Expect(Bind({ "7", "mood=wild", "2.5" }, Values, Err), "bind positional + named: " + Err.S);
			FSwagRunInputs In;
			In.Args = Values;
			FSwagRunner Runner(C.Program.ToSharedRef(), FSwagRunnerLimits(), In);
			Runner.Tick(0.1, 2000, Room);
			Expect(Contains(Room.Log, "print: b 7 m wild s 2.5"), "bound args reach the program (named ones skip their place)");
			Expect(Runner.SetArg(FName("speed"), FSwagValue::MakeFloat(9.5)) && !Runner.SetArg(FName("speed"), FSwagValue::MakeInt(9))
				&& !Runner.SetArg(FName("nope"), FSwagValue::MakeInt(1)), "SetArg: right type only, known args only");

			Expect(!Bind({ "bright" }, Values, Err) && Err == FString("'brightness' should be a whole number, like 5, but got \"bright\""), "wrong type: " + Err.S);
			Expect(!Bind({ "1", "a", "2", "yes", "blue", "extra" }, Values, Err) && Err.StartsWith("Too many args - it takes 5"), "too many: " + Err.S);
			Expect(!Bind({ "brightness=1", "brightness=2" }, Values, Err) && Err == FString("'brightness' was given twice"), "twice: " + Err.S);
			Expect(Bind({ "-4", "a=b", "3", "on", "#00ff00" }, Values, Err) && Values[0].I == -4 && Values[1].GetString() == FString("a=b") && Values[3].B, "negative ints, '=' in a plain word, on = true: " + Err.S);
		}
	}
	R = Run("args: no default", R"(
arg a
)", 1);
	Expect(Contains(R, "An arg needs a type or a default value"), "an untyped arg needs a default");
	R = Run("args: typed, no default", R"(
arg int a
arg string s
print "a={a} s=[{s}]"
)", 1);
	Expect(Contains(R, "print: a=0 s=[]"), "a typed arg without a default starts at its type's zero");
	R = Run("args: mistakes", R"(
arg int b = "x"
arg c = [1, 2]
arg d = 1
arg d = 2
void f()
    arg int e = 1
)", 1);
	Expect(Contains(R, "'b' is int, but its default is"), "default must match the type");
	Expect(Contains(R, "An arg's default must be a plain value"), "default must be a plain value");
	Expect(Contains(R, "'d' already exists"), "no duplicate args");
	Expect(Contains(R, "Args go at the top level of a program"), "args only at the top level");
	{
		FRoom Room;
		FSwagCompileResult Listen = Swag::Compile("when tick\n    print 1\n", FSwagDialect(), Room, &Disk, FString("/main.swag"));
		FSwagCompileResult Once = Swag::Compile("on begin\n    print 1\n", FSwagDialect(), Room, &Disk, FString("/main.swag"));
		Expect(Listen.Program && FSwagRunner(Listen.Program.ToSharedRef()).IsListening(), "a ticking program listens (stays alive between ticks)");
		Expect(Once.Program && !FSwagRunner(Once.Program.ToSharedRef()).IsListening(), "an on-begin-only program doesn't");
	}
	R = Run("spell is just a word now", R"(
spell is "fireball"
print spell
)", 1);
	Expect(Contains(R, "print: fireball"), "'spell' is an ordinary name");

	// `this` is a synonym for `me`
	{
		std::vector<std::string> T = Run("this == me", R"(
print "{this}"
if this is me then print "same device"
when this.toggled
    print "this toggled"
lamp.toggle
)", 3, false, FSwagRunInputs{ {}, FSwagValue::MakeDevice(FName("lamp")) });
		Expect(Contains(T, "print: lamp"), "this reads as the runner's device");
		Expect(Contains(T, "print: same device"), "this and me compare equal");
		Expect(Contains(T, "print: this toggled"), "when this.event works like when me.event");

		T = Run("This is case-insensitive", R"(
print "{THIS}"
)", 3, false, FSwagRunInputs{ {}, FSwagValue::MakeDevice(FName("lamp")) });
		Expect(Contains(T, "print: lamp"), "THIS works too (keywords are case-insensitive)");
	}

	// when me.event: handlers on the runner's own device (engine scripts attached to many entities)
	{
		std::vector<std::string> M = Run("when me.event", R"(
when me.toggled
    print "me toggled"
lamp.toggle
)", 3, false, FSwagRunInputs{ {}, FSwagValue::MakeDevice(FName("lamp")) });
		Expect(Contains(M, "print: me toggled"), "when me.event fires for the runner's own device");

		M = Run("when me.event other device", R"(
when me.toggled
    print "wrong device"
lamp.toggle
)", 3, false, FSwagRunInputs{ {}, FSwagValue::MakeDevice(FName("door")) });
		Expect(!Contains(M, "print: wrong device"), "when me.event ignores other devices");

		M = Run("when me.event without me", R"(
when me.toggled
    print "no me"
lamp.toggle
)");
		Expect(!Contains(M, "print: no me") && !Contains(M, "error"), "when me.event compiles and stays quiet with no me");

		M = Run("when me bad syntax", R"(
when me
    print "x"
)");
		Expect(Contains(M, "Expected '.' and an event after 'me'"), "when me without an event is a clear error");
	}

	// Maps: ["key": value] literals, map<K, V> types, a missing key is null, foreach in insertion order
	{
		auto M = Run("map basics", R"(
stock = ["gold": 10, "wood": 3]
print stock["gold"]
print stock["iron"] ?? 0
stock["iron"] = 7
stock["gold"] += 5
print stock
print stock.count
print stock.has("wood")
stock["wood"] = null
print stock.has("wood")
print stock.remove("gold")
print stock.remove("gold")
print stock
empty = [:]
print empty
print empty.count
)");
		Expect(Contains(M, "print: 10") && Contains(M, "print: 0"), "map index and ?? on a missing key");
		Expect(Contains(M, "print: [\"gold\": 15, \"wood\": 3, \"iron\": 7]"), "map prints in insertion order, += updates in place");
		Expect(Contains(M, "print: 3") && Contains(M, "print: true") && Contains(M, "print: false"), "count, has, null removes");
		Expect(Contains(M, "print: [\"iron\": 7]") && Contains(M, "print: [:]"), "remove and the empty map");

		M = Run("map foreach", R"(
map<string, int> scores = ["ann": 3, "bo": 5, "cy": 1]
foreach name in scores
    print "key {name}"
total = 0
foreach name, score in scores
    total += score
    print "{name}={score}"
print total
foreach i, x in [10, 20]
    print "{i}:{x}"
foreach (k, v in scores) { if (k == "bo") { scores[k] = null; } }
print scores
print keys(scores)
print scores.values
)");
		Expect(Contains(M, "print: key ann") && Contains(M, "print: bo=5") && Contains(M, "print: 9"), "foreach over keys and key, value");
		Expect(Contains(M, "print: 0:10") && Contains(M, "print: 1:20"), "foreach index, item over an array");
		Expect(Contains(M, "print: [\"ann\": 3, \"cy\": 1]"), "removing inside foreach is safe");
		Expect(Contains(M, "print: [ann, cy]") && Contains(M, "print: [3, 1]"), "keys and values in order");

		M = Run("map types", R"(
map<string, int> stock = [:]
stock["gold"] = "lots"
)");
		Expect(Contains(M, "Each value of this map is an int"), "a typed map checks its values");
		M = Run("map key types", R"(
map<string, int> stock = [:]
print stock[3]
x = [1.5: "a"]
)");
		Expect(Contains(M, "This map's keys are string, so the key can't be an int"), "a typed map checks its keys");
		Expect(Contains(M, "A map key must be text, a whole number"), "floats can't be keys");
		M = Run("map mixed literal", R"(
x = ["a": 1, "b": "two"]
)");
		Expect(Contains(M, "Every value in a map must be the same type"), "map literal values agree");
		M = Run("map literal syntax", R"(
x = ["a": 1, "b"]
)");
		Expect(Contains(M, "Expected ':' after the key"), "a map entry without a value is a clear error");
		M = Run("map add", R"(
m = [:]
m.add 3
)");
		Expect(Contains(M, "Maps don't use add"), "add on a map points to m[key] = value");

		M = Run("map runtime key", R"(
void put(m, k)
    m[k] = 1
m = [:]
put(m, 1.5)
)");
		Expect(Contains(M, "A map key must be text, a whole number, true/false, an enum value or a device - not a float"), "a bad key found at runtime");

		M = Run("map keys of many kinds", R"(
enum Mode { Low, High }
m = [:]
m[1] = "int"
m[true] = "bool"
m[Mode.High] = "enum"
m[lamp] = "device"
m["1"] = "text"
print m[1]
print m["1"]
print m[Mode.High]
print m[lamp]
print m.count
copied = copy(m)
copied[1] = "changed"
print m[1]
print copied[1]
print m == copied
)");
		Expect(Contains(M, "print: int") && Contains(M, "print: text") && Contains(M, "print: enum") && Contains(M, "print: device"), "int, text, enum and device keys stay apart");
		Expect(Contains(M, "print: 5") && Contains(M, "print: changed") && Contains(M, "print: false"), "copy makes a separate map");

		M = Run("map in struct and nested", R"(
struct Inventory
    map<string, int> items
    owner = "ann"
a = Inventory()
b = Inventory()
a.items["gold"] = 1
print b.items.count
map<string, map<string, int>> byPlayer = [:]
byPlayer["ann"] = ["gold": 2]
print byPlayer["ann"]["gold"]
print byPlayer
)");
		Expect(Contains(M, "print: 0") && Contains(M, "print: 2"), "struct maps start fresh; maps nest");
		Expect(Contains(M, "print: [\"ann\": [\"gold\": 2]]"), "nested map prints");

		M = Run("map literal over lines", R"(
prices = [
    "gold": 10,
    "wood": 2
]
print prices["wood"]
)");
		Expect(Contains(M, "print: 2"), "a map literal can span lines");

		M = Run("host-made collections", R"(
foreach n in shop.names
    print "sells {n}"
p = shop.prices
print p["axe"]
print p["tags"]
junk = 0
while junk < 60
    tmp = [junk]
    q = shop.prices // a collection can land mid-call, between the host's two allocations
    assert(q["tags"][0] == "sharp")
    junk++
print p
print shop.many(3)
)");
		Expect(Contains(M, "print: sells rope") && Contains(M, "print: 12") && Contains(M, "print: [sharp]"), "a device function can return arrays and maps");
		Expect(Contains(M, "print: [\"axe\": 12, \"tags\": [sharp]]") && Contains(M, "print: [0, 1, 2]"), "host-made collections survive garbage collection");
		M = Run("host-made collection too big", R"(
x = shop.many(500)
)");
		Expect(Contains(M, "Out of memory"), "a host collection past the heap limit fails the call cleanly");
		Expect(!SwagHeap::InHostCall() && SwagHeap::NewArray({}).IsNull(), "SwagHeap only works inside a host call");

		// Many keys: the index grows and stays right, and garbage collection keeps maps alive
		M = Run("map growth", R"(
m = [:]
i = 0
while i < 40
    m["k{i}"] = i
    i++
junk = 0
while junk < 200
    tmp = [1, 2, 3]
    junk++
print m["k0"] + m["k15"] + m["k39"]
print m.count
i = 0
while i < 40
    if i % 2 == 0
        m["k{i}"] = null
    i++
print m.count
print m["k15"]
print m["k16"] ?? -1
)", 20);
		Expect(Contains(M, "print: 54") && Contains(M, "print: 40") && Contains(M, "print: 20") && Contains(M, "print: 15") && Contains(M, "print: -1"), "a big map grows, survives GC and shrinks");
	}

	ScriptDevices();
	printf("\n%s: %d failure(s)\n", Failures ? "FAILED" : "PASSED", Failures);
	return Failures ? 1 : 0;
}
