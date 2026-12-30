#include "test_harness.hpp"

using namespace graph;

static_assert(Producer<InputHandle<int>>);
static_assert(Producer<SourceHandle<int>>);
static_assert(Producer<ComputeHandle<std::string>>);
static_assert(!Producer<ComputeHandle<void>>);
static_assert(ComputeNodeHandle<ComputeHandle<void>>);
static_assert(ComputeNodeHandle<ComputeHandle<int>>);
static_assert(!ComputeNodeHandle<SourceHandle<int>>);

struct IntOutFromConstRef {
    void operator()(const int&, int& out) const { out = 0; }
};
struct IntOutFromTwoConstRefs {
    void operator()(const int&, const double&, int& out) const { out = 0; }
};
struct IntOutByValue {
    void operator()(int, int& out) const { out = 0; }
};
struct IntOutFromConstRefWithCtx {
    void operator()(const int&, int& out, RunContext&) const { out = 0; }
};
struct VoidFromConstRef {
    void operator()(const int&) const {}
};
struct VoidFromConstRefWithCtx {
    void operator()(const int&, RunContext&) const {}
};
struct IntReturningConstRef {
    int operator()(const int&) const { return 0; }
};
struct IntOutReturningValue {
    int operator()(const int&, int& out) const { return out; }
};
struct IntOutMutableRef {
    void operator()(int&, int& out) const { out = 0; }
};
struct NoDefaultOutput {
    explicit NoDefaultOutput(int) {}
};

template <class TOut>
concept CanCompute = requires(GraphBuilder& builder) {
    builder.compute<TOut>();
};
struct ThrowingDestructor {
    ~ThrowingDestructor() noexcept(false) {}
};

static_assert(CanCompute<int>);
static_assert(CanCompute<void>);
static_assert(!CanCompute<NoDefaultOutput>);
static_assert(!CanCompute<ThrowingDestructor>);

template <class TOut, class Up, class Fn>
concept CanComputeOne = requires(GraphBuilder& builder, const Up& up, Fn fn) {
    builder.compute<TOut>().depends_on(up, fn);
};

static_assert(CanComputeOne<int, SourceHandle<int>, IntOutFromConstRef>);
static_assert(CanComputeOne<int, SourceHandle<int>, IntOutByValue>);
static_assert(CanComputeOne<int, SourceHandle<int>, IntOutFromConstRefWithCtx>);
static_assert(CanComputeOne<void, SourceHandle<int>, VoidFromConstRef>);
static_assert(CanComputeOne<void, SourceHandle<int>, VoidFromConstRefWithCtx>);
static_assert(CanComputeOne<int, ComputeHandle<int>, IntOutFromConstRef>);
static_assert(
    !CanComputeOne<int, SourceHandle<std::string>, IntOutFromConstRef>);
static_assert(!CanComputeOne<int, SourceHandle<int>, IntOutMutableRef>);
static_assert(!CanComputeOne<void, SourceHandle<int>, IntOutFromConstRef>);
static_assert(!CanComputeOne<int, ComputeHandle<void>, IntOutFromConstRef>);
static_assert(!CanComputeOne<int, SourceHandle<int>, VoidFromConstRef>);
static_assert(!CanComputeOne<int, SourceHandle<int>, IntReturningConstRef>);
static_assert(!CanComputeOne<int, SourceHandle<int>, IntOutReturningValue>);
static_assert(!CanComputeOne<void, SourceHandle<int>, IntReturningConstRef>);

template <class TOut, class Up1, class Up2, class Fn>
concept CanComputeTwo = requires(GraphBuilder& builder, const Up1& a,
                                 const Up2& b, Fn fn) {
    builder.compute<TOut>().depends_on(a, b, fn);
};

static_assert(CanComputeTwo<int, SourceHandle<int>, SourceHandle<double>,
                            IntOutFromTwoConstRefs>);
static_assert(!CanComputeTwo<int, SourceHandle<std::string>,
                             SourceHandle<double>, IntOutFromTwoConstRefs>);

struct SourceOutWithCtx {
    void operator()(int& out, RunContext&) const { out = 1; }
};
struct SourceOutNoArgs {
    void operator()(int& out) const { out = 1; }
};
struct MutableSourceFunctor {
    void operator()(int& out) { out = 1; }
};
struct SourceWrongArgs {
    void operator()(double, int& out) const { out = 1; }
};
struct SourceReturningValue {
    int operator()() const { return 1; }
};
struct SourceOutReturningValue {
    int operator()(int& out) const { return out; }
};
struct NoDefaultSource {
    void operator()(NoDefaultOutput&) const {}
};

template <class T, class Fn>
concept CanSource = requires(GraphBuilder& builder, Fn fn) {
    builder.source<T>(fn);
};

static_assert(CanSource<int, SourceOutWithCtx>);
static_assert(CanSource<int, SourceOutNoArgs>);
static_assert(!CanSource<int, MutableSourceFunctor>);
static_assert(!CanSource<int, SourceWrongArgs>);
static_assert(!CanSource<int, SourceReturningValue>);
static_assert(!CanSource<int, SourceOutReturningValue>);
static_assert(!CanSource<NoDefaultOutput, NoDefaultSource>);

template <class Inputs, class H, class V>
concept CanSetInput = requires(Inputs& inputs, const H& handle, V value) {
    inputs.bind(handle, value);
};
static_assert(CanSetInput<RunInputs, InputHandle<int>, int>);
static_assert(!CanSetInput<RunInputs, SourceHandle<int>, int>);
static_assert(!CanSetInput<RunInputs, ComputeHandle<int>, int>);
static_assert(!CanSetInput<RunInputs, InputHandle<int>, double>);

struct Immovable {
    Immovable() = default;
    Immovable(const Immovable&) = delete;
    Immovable& operator=(const Immovable&) = delete;
};

template <class T>
concept CanDeclareInput = requires(GraphBuilder& builder) {
    builder.input<T>();
};

static_assert(CanDeclareInput<int>);
static_assert(CanDeclareInput<std::string>);
static_assert(!CanDeclareInput<Immovable>);
static_assert(!CanDeclareInput<int[3]>);
static_assert(!CanSetInput<RunInputs, InputHandle<Immovable>, Immovable>);
