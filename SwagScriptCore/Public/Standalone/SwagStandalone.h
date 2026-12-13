// The Unreal Core types SwagScriptCore uses, rebuilt on the C++ standard library, for builds without Unreal
// (the tests, a command-line swag, another engine). Included through SwagPlatform.h when SWAG_STANDALONE is defined.
// Only what the core needs: add to it when the core starts using something new, so both builds keep compiling.
// TCHAR is char here; Unreal uses wide chars, which the real code handles through TEXT().
#pragma once
#include <algorithm>
#include <cassert>
#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#define SWAGSCRIPTCORE_API
#if defined(_MSC_VER)
	#define FORCEINLINE __forceinline
#else
	#define FORCEINLINE inline __attribute__((always_inline))
#endif
#define TEXT(x) x
#define check(x) assert(x)

using int32 = int32_t;
using int64 = int64_t;
using uint8 = uint8_t;
using uint32 = uint32_t;
using uint64 = uint64_t;
using TCHAR = char;
constexpr int32 INDEX_NONE = -1;

template <typename T> std::remove_reference_t<T>&& MoveTemp(T&& V) { return std::move(V); }
template <typename F> using TFunction = std::function<F>;

enum class EAllowShrinking { No, Yes };
namespace ESearchCase { enum Type { CaseSensitive, IgnoreCase }; }

template <typename T> struct TNumericLimits { static constexpr T Lowest() { return std::numeric_limits<T>::lowest(); } };

template <typename T>
struct TGuardValue
{
	T& Ref; T Old;
	TGuardValue(T& InRef, const T& New) : Ref(InRef), Old(InRef) { Ref = New; }
	~TGuardValue() { Ref = Old; }
};

inline bool EqualsIgnoreCase(std::string_view A, std::string_view B)
{
	if (A.size() != B.size()) return false;
	for (size_t i = 0; i < A.size(); ++i) if (std::tolower((unsigned char)A[i]) != std::tolower((unsigned char)B[i])) return false;
	return true;
}

// ---- TArray ----
template <typename T>
class TArray
{
public:
	std::vector<T> V;
	TArray() = default;
	TArray(std::initializer_list<T> L) : V(L) {}
	int32 Num() const { return (int32)V.size(); }
	bool IsEmpty() const { return V.empty(); }
	bool IsValidIndex(int32 i) const { return i >= 0 && i < Num(); }
	int32 Add(const T& X) { V.push_back(X); return Num() - 1; }
	int32 Add(T&& X) { V.push_back(std::move(X)); return Num() - 1; }
	T& Add_GetRef(T&& X) { V.push_back(std::move(X)); return V.back(); }
	int32 AddUnique(const T& X) { for (int32 i = 0; i < Num(); ++i) if (V[i] == X) return i; return Add(X); }
	void AddDefaulted() { V.emplace_back(); }
	T& AddDefaulted_GetRef() { V.emplace_back(); return V.back(); }
	void Push(const T& X) { V.push_back(X); }
	void Push(T&& X) { V.push_back(std::move(X)); }
	template <typename K> int32 IndexOfByKey(const K& Key) const { for (int32 i = 0; i < (int32)V.size(); ++i) if (V[i] == Key) return i; return INDEX_NONE; }
	T Pop(EAllowShrinking = EAllowShrinking::Yes) { T X = std::move(V.back()); V.pop_back(); return X; }
	T& Last() { return V.back(); }
	const T& Last() const { return V.back(); }
	void SetNum(int32 N, EAllowShrinking = EAllowShrinking::Yes) { V.resize(N); }
	void Reset() { V.clear(); }
	void Reserve(int32 N) { V.reserve(N); }
	void Append(const TArray& O) { V.insert(V.end(), O.V.begin(), O.V.end()); }
	void Append(TArray&& O) { for (auto& X : O.V) V.push_back(std::move(X)); O.V.clear(); }
	void Append(const T* P, int32 N) { V.insert(V.end(), P, P + N); }
	T* GetData() { return V.data(); }
	const T* GetData() const { return V.data(); }
	T& operator[](int32 i) { assert(i >= 0 && i < Num()); return V[i]; }
	const T& operator[](int32 i) const { assert(i >= 0 && i < Num()); return V[i]; }
	auto begin() { return V.begin(); } auto end() { return V.end(); }
	auto begin() const { return V.begin(); } auto end() const { return V.end(); }
	template <typename P> int32 RemoveAll(P Pred) { auto It = std::remove_if(V.begin(), V.end(), Pred); int32 R = (int32)(V.end() - It); V.erase(It, V.end()); return R; }
	void RemoveAt(int32 i, int32 Count = 1) { V.erase(V.begin() + i, V.begin() + i + Count); }
	template <typename P> bool ContainsByPredicate(P Pred) const { return std::any_of(V.begin(), V.end(), Pred); }
	template <typename P> int32 IndexOfByPredicate(P Pred) const { for (int32 i = 0; i < Num(); ++i) if (Pred(V[i])) return i; return INDEX_NONE; }
	template <typename P> const T* FindByPredicate(P Pred) const { for (const T& X : V) if (Pred(X)) return &X; return nullptr; }
	template <typename P> void StableSort(P Pred) { std::stable_sort(V.begin(), V.end(), Pred); }
	template <typename P> void Sort(P Pred) { std::sort(V.begin(), V.end(), Pred); }
	bool Contains(const T& X) const { return std::find(V.begin(), V.end(), X) != V.end(); }
};

template <typename T>
class TConstArrayView
{
public:
	const T* D = nullptr; int32 N = 0;
	TConstArrayView(const T* InD, int32 InN) : D(InD), N(InN) {}
	int32 Num() const { return N; }
	bool IsEmpty() const { return N == 0; }
	const T& operator[](int32 i) const { assert(i >= 0 && i < N); return D[i]; }
	const T* begin() const { return D; } const T* end() const { return D + N; }
};

// ---- strings ----
class FString;
class FStringView
{
public:
	std::string_view S;
	FStringView() = default;
	FStringView(const char* P) : S(P) {}
	FStringView(std::string_view InS) : S(InS) {}
	FStringView(const FString& F);
	int32 Len() const { return (int32)S.size(); }
	bool IsEmpty() const { return S.empty(); }
	char operator[](int32 i) const { assert(i >= 0 && i < Len()); return S[i]; }
	FStringView Mid(int32 Start, int32 Count) const { return FStringView(S.substr(Start, Count)); }
	bool Equals(const char* O, ESearchCase::Type C = ESearchCase::CaseSensitive) const { return C == ESearchCase::IgnoreCase ? EqualsIgnoreCase(S, O) : S == O; }
	auto begin() const { return S.begin(); } auto end() const { return S.end(); }
};

class FString
{
public:
	std::string S;
	FString() = default;
	FString(const char* P) : S(P) {}
	explicit FString(FStringView V) : S(V.S) {}
	FString(std::string InS) : S(std::move(InS)) {}
	const char* operator*() const { return S.c_str(); }
	int32 Len() const { return (int32)S.size(); }
	bool IsEmpty() const { return S.empty(); }
	char operator[](int32 i) const { return S[i]; }
	void AppendChar(char C) { S.push_back(C); }
	void Reset() { S.clear(); }
	bool EndsWith(const char* P) const { std::string Suf(P); if (Suf.size() > S.size()) return false; return EqualsIgnoreCase(S.substr(S.size() - Suf.size()), Suf); }
	FString Replace(const char* From, const char* To) const { std::string R = S, F = From, T = To; size_t p = 0; while (!F.empty() && (p = R.find(F, p)) != std::string::npos) { R.replace(p, F.size(), T); p += T.size(); } return FString(R); }
	FString ToLower() const { std::string R = S; for (char& c : R) c = (char)tolower((unsigned char)c); return FString(R); }
	FString ToUpper() const { std::string R = S; for (char& c : R) c = (char)toupper((unsigned char)c); return FString(R); }
	bool FindChar(char C, int32& Index) const { size_t p = S.find(C); Index = p == std::string::npos ? INDEX_NONE : (int32)p; return p != std::string::npos; }
	FString RightChop(int32 N) const { return N >= (int32)S.size() ? FString() : FString(S.substr(N)); }
	FString Left(int32 N) const { return FString(S.substr(0, N)); }
	FString& operator+=(const FString& O) { S += O.S; return *this; }
	FString& operator+=(const char* O) { S += O; return *this; }
	FString& operator+=(char C) { S += C; return *this; }
	bool Equals(const FString& O, ESearchCase::Type C = ESearchCase::CaseSensitive) const { return C == ESearchCase::IgnoreCase ? EqualsIgnoreCase(S, O.S) : S == O.S; }
	bool Equals(const char* O, ESearchCase::Type C = ESearchCase::CaseSensitive) const { return Equals(FString(O), C); }
	bool operator==(const FString& O) const { return EqualsIgnoreCase(S, O.S); } // Unreal: case-insensitive
	bool operator<(const FString& O) const { return S.compare(O.S) < 0; } // Unreal compares case-insensitively; close enough for sorting
	bool StartsWith(const char* P) const { return S.rfind(P, 0) == 0; }
	bool IsNumeric() const { if (S.empty()) return false; char* End; std::strtod(S.c_str(), &End); return *End == 0; }
	FString TrimStartAndEnd() const { size_t a = S.find_first_not_of(" \t"), b = S.find_last_not_of(" \t"); return a == std::string::npos ? FString() : FString(S.substr(a, b - a + 1)); }
	static FString Printf(const char* Fmt, ...)
	{
		char Buf[4096]; va_list A; va_start(A, Fmt); vsnprintf(Buf, sizeof(Buf), Fmt, A); va_end(A); return FString(Buf);
	}
	static FString SanitizeFloat(double D, int32 MinFrac = 1)
	{
		char Buf[64]; snprintf(Buf, sizeof(Buf), "%.6f", D); std::string R(Buf);
		while (R.back() == '0') R.pop_back();
		if (R.back() == '.') { if (MinFrac > 0) R += "0"; else R.pop_back(); }
		return FString(R);
	}
	static FString ChrN(int32 N, char C) { return FString(std::string(N, C)); }
	static FString Join(const TArray<FString>& A, const char* Sep) { std::string R; for (int32 i = 0; i < A.Num(); ++i) { if (i) R += Sep; R += A[i].S; } return FString(R); }
};
inline FStringView::FStringView(const FString& F) : S(F.S) {}
inline FString operator+(const FString& A, const FString& B) { return FString(A.S + B.S); }
inline FString operator+(const char* A, const FString& B) { return FString(std::string(A) + B.S); }
inline FString operator+(const FString& A, const char* B) { return FString(A.S + B); }

class FName
{
public:
	std::string S;
	FName() = default;
	explicit FName(const char* P) : S(P) {}
	FString ToString() const { return FString(S); }
	bool IsNone() const { return S.empty(); }
	bool operator==(const FName& O) const { return EqualsIgnoreCase(S, O.S); }
	bool operator!=(const FName& O) const { return !(*this == O); }
};
inline const FName NAME_None;

// ---- containers ----
template <typename K, typename V> struct TPair { K Key; V Value; };

template <typename K, typename V>
class TMap
{
public:
	std::vector<std::unique_ptr<TPair<K, V>>> Items; // pointer-stable, like Unreal's in practice for our use
	TMap() = default;
	TMap(std::initializer_list<std::pair<K, V>> L) { for (auto& P : L) Add(P.first, P.second); }
	V* Find(const K& Key) { for (auto& P : Items) if (P->Key == Key) return &P->Value; return nullptr; }
	const V* Find(const K& Key) const { for (auto& P : Items) if (P->Key == Key) return &P->Value; return nullptr; }
	bool Contains(const K& Key) const { return Find(Key) != nullptr; }
	V& Add(const K& Key, V Value) { if (V* E = Find(Key)) { *E = std::move(Value); return *E; } Items.push_back(std::make_unique<TPair<K, V>>(TPair<K, V>{ Key, std::move(Value) })); return Items.back()->Value; }
	V& FindChecked(const K& Key) { V* E = Find(Key); assert(E); return *E; }
	V& operator[](const K& Key) { return FindChecked(Key); }
	template <typename A> void GenerateKeyArray(TArray<A>& Out) const { for (auto& P : Items) Out.Add(P->Key); }
	struct It { typename std::vector<std::unique_ptr<TPair<K, V>>>::const_iterator I; TPair<K, V>& operator*() const { return **I; } It& operator++() { ++I; return *this; } bool operator!=(const It& O) const { return I != O.I; } };
	It begin() const { return It{ Items.begin() }; } It end() const { return It{ Items.end() }; }
};

template <typename T>
class TSet
{
public:
	TArray<T> A;
	void Add(const T& X) { if (!A.Contains(X)) A.Add(X); }
	bool Contains(const T& X) const { return A.Contains(X); }
};

// ---- pointers ----
template <typename T>
class TUniquePtr : public std::unique_ptr<T>
{
public:
	using std::unique_ptr<T>::unique_ptr;
	using std::unique_ptr<T>::operator=;
	TUniquePtr() = default;
	TUniquePtr(std::nullptr_t) {}
	template <typename U> TUniquePtr(TUniquePtr<U>&& O) : std::unique_ptr<T>(O.release()) {}
	template <typename U> TUniquePtr& operator=(TUniquePtr<U>&& O) { this->reset(O.release()); return *this; }
	T* Get() const { return this->get(); }
};
template <typename T, typename... A> TUniquePtr<T> MakeUnique(A&&... Args) { return TUniquePtr<T>(new T(std::forward<A>(Args)...)); }

template <typename T> class TSharedRef;
template <typename T>
class TSharedPtr
{
public:
	std::shared_ptr<T> P;
	TSharedPtr() = default;
	template <typename O> TSharedPtr(const TSharedRef<O>& R) : P(R.P) {}
	bool IsValid() const { return (bool)P; }
	explicit operator bool() const { return (bool)P; }
	TSharedRef<T> ToSharedRef() const { return TSharedRef<T>(P); }
	T* operator->() const { return P.get(); }
	T& operator*() const { return *P; }
};
template <typename T>
class TSharedRef
{
public:
	std::shared_ptr<T> P;
	explicit TSharedRef(std::shared_ptr<T> In) : P(std::move(In)) { assert(P); }
	template <typename O> TSharedRef(const TSharedRef<O>& R) : P(R.P) {}
	T* operator->() const { return P.get(); }
	T& operator*() const { return *P; }
};
template <typename T, typename... A> TSharedRef<T> MakeShared(A&&... Args) { return TSharedRef<T>(std::make_shared<T>(std::forward<A>(Args)...)); }

// ---- math / chars ----
struct FMemory
{
	static void* Memcpy(void* Dst, const void* Src, size_t Size) { return std::memcpy(Dst, Src, Size); }
	static void* Memzero(void* Dst, size_t Size) { return std::memset(Dst, 0, Size); }
};

struct FMath
{
	template <typename T> static T Abs(T V) { return V < 0 ? -V : V; }
	static double Sqrt(double V) { return std::sqrt(V); }
	static double Pow(double A, double B) { return std::pow(A, B); }
	static double FloorToDouble(double V) { return std::floor(V); }
	static double CeilToDouble(double V) { return std::ceil(V); }
	static bool IsNaN(double V) { return std::isnan(V); }

	template <typename T> static T Max(T A, T B) { return A > B ? A : B; }
	template <typename T> static T Min(T A, T B) { return A < B ? A : B; }
	template <typename T> static T Min3(T A, T B, T C) { return Min(A, Min(B, C)); }
	static double Fmod(double A, double B) { return std::fmod(A, B); }
	static float FRand() { return (float)std::rand() / ((float)RAND_MAX + 1.0f); }
	static double FRandRange(double A, double B) { return A + (B - A) * FRand(); }
};
struct FChar
{
	static bool IsDigit(char C) { return C >= '0' && C <= '9'; }
	static bool IsAlpha(char C) { return std::isalpha((unsigned char)C) != 0; }
	static bool IsAlnum(char C) { return std::isalnum((unsigned char)C) != 0; }
	static char ToLower(char C) { return (char)std::tolower((unsigned char)C); }
};
struct FCString
{
	static double Atod(const char* S) { return std::atof(S); }
	static int64 Atoi64(const char* S) { return std::atoll(S); }
};
