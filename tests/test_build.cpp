#include "test_harness.hpp"

using namespace graph;
using namespace test_support;
using namespace std::chrono_literals;

TEST(duplicate_dependency_build_error) {
    GraphBuilder builder;
    auto root = builder.source<int>([](int& out, RunContext&) { out = 1; });
    auto node = builder.compute<int>().depends_on(root).depends_on(root).then(
        [](const int& a, const int& b, int& out) { out = a + b; });

    bool caught = false;
    try {
        (void)builder.build();
    } catch (const BuildError& error) {
        caught = true;
        const Diagnostic* diagnostic = find_diagnostic(
            error, "E_DUPLICATE_DEPENDENCY", node.node());
        CHECK(diagnostic != nullptr);
        CHECK(diagnostic->location.line() > 0);
        CHECK(!diagnostic->message.empty());
    }
    CHECK(caught);

    // A failed build does not consume the builder, but the invalid edge stays
    // recorded, so repeated build() calls still fail.
    auto extra = builder.source<int>([](int& out) { out = 2; });
    CHECK(extra.node() != kInvalidNode);
    CHECK_THROWS_AS((void)builder.build(), BuildError);
}

TEST(wrong_graph_and_builder_state) {
    GraphBuilder builder_a;
    GraphBuilder builder_b;

    auto a_data = builder_a.source<int>(
        [](int& out, RunContext&) { out = 10; });
    auto b_data = builder_b.source<int>(
        [](int& out, RunContext&) { out = 20; });

    // A foreign handle is rejected before any node is added to builder_a.
    CHECK_THROWS_AS((void)builder_a.compute<int>().depends_on(
                        b_data, [](const int& in, int& out) { out = in + 1; }),
                    WrongGraphError);

    auto a_compute = builder_a.compute<int>().depends_on(
        a_data, [](const int& in, int& out) { out = in + 1; });

    Graph graph_a = builder_a.build();
    Graph graph_b = builder_b.build();

    auto pool = std::make_shared<ThreadPool>(2);
    Run run_a = graph_a.start(pool);
    Run run_b = graph_b.start(pool);

    CHECK(run_a.get(a_data) == 10);
    CHECK(run_a.get(a_compute) == 11);
    CHECK(run_b.get(b_data) == 20);
    CHECK(run_a.wait().nodes.size() == 2);
    CHECK(run_b.wait().ok());

    CHECK_THROWS_AS(run_a.get(b_data), WrongGraphError);
    CHECK_THROWS_AS((void)run_b.get(a_compute), WrongGraphError);

    // The failed cross-graph call did not add any node.
    CHECK(a_compute.node() == 1);
    CHECK(a_data.node() == 0);

    CHECK_THROWS_AS(builder_a.build(), InvalidBuilderState);
    CHECK_THROWS_AS((void)builder_a.input<int>(), InvalidBuilderState);
    CHECK_THROWS_AS((void)builder_a.source<int>([](int& out) { out = 0; }),
                    InvalidBuilderState);
    CHECK_THROWS_AS((void)builder_a.compute<int>(), InvalidBuilderState);
    CHECK_THROWS_AS((void)builder_a.compute<int>().depends_on(
                        a_data, [](const int& in, int& out) { out = in; }),
                    InvalidBuilderState);
}

TEST(locations_kinds_and_node_ids) {
    GraphBuilder builder;

    const int data_line = __LINE__ + 1;
    auto input_node = builder.input<int>(1);
    const int source_line = __LINE__ + 1;
    auto source_node = builder.source<int>(
        [](int& out, RunContext&) { out = 2; });
    const int compute_line = __LINE__ + 1;
    auto compute_node = builder.compute<void>().depends_on(
        input_node, source_node, [](const int&, const int&) {});
    (void)compute_line;

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(2);
    Run run = graph.run_to_completion(pool);
    RunReport report = run.wait();
    CHECK(report.ok());
    CHECK(report.nodes.size() == 3);

    CHECK(input_node.node() == 0);
    CHECK(source_node.node() == 1);
    CHECK(compute_node.node() == 2);

    const NodeReport& input_report = report.nodes[input_node.node()];
    CHECK(input_report.kind == NodeKind::Input);
    CHECK(input_report.state == NodeState::Succeeded);
    CHECK(input_report.location.line() ==
          static_cast<std::uint32_t>(data_line));
    CHECK(
        std::string(input_report.location.file_name()).find("test_build.cpp") !=
        std::string::npos);

    const NodeReport& source_report = report.nodes[source_node.node()];
    CHECK(source_report.kind == NodeKind::Source);
    CHECK(source_report.state == NodeState::Succeeded);
    CHECK(source_report.location.line() ==
          static_cast<std::uint32_t>(source_line));

    const NodeReport& compute_report = report.nodes[compute_node.node()];
    CHECK(compute_report.kind == NodeKind::Compute);
    CHECK(compute_report.state == NodeState::Succeeded);
    CHECK(compute_report.location.line() ==
          static_cast<std::uint32_t>(compute_line));
}

TEST(empty_graph) {
    GraphBuilder builder;
    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(1);

    Run run = graph.run_to_completion(pool);
    RunReport report = run.wait();
    CHECK(report.ok());
    CHECK(report.nodes.empty());
    CHECK(run.done());

    // `{}` selects RunOptions, not RunInputs.
    Run default_started = graph.start(pool, {});
    CHECK(default_started.wait().ok());
    Run default_ran = graph.run_to_completion(pool, {});
    CHECK(default_ran.done());

    Graph default_graph;
    CHECK_THROWS_AS(default_graph.start(pool), std::logic_error);
    CHECK_THROWS_AS(graph.start(nullptr), std::invalid_argument);
}

TEST(functor_construction_throw_leaves_builder_usable) {
    struct ThrowingCopyCallback {
        ThrowingCopyCallback() = default;
        ThrowingCopyCallback(const ThrowingCopyCallback&) {
            throw CustomError(17);
        }
        ThrowingCopyCallback(ThrowingCopyCallback&&) = default;
        void operator()(int& out) const { out = 1; }
    };

    GraphBuilder builder;
    ThrowingCopyCallback callback;
    CHECK_THROWS_AS((void)builder.source<int>(callback), CustomError);

    auto ok = builder.source<int>([](int& out) { out = 2; });
    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(1);
    Run run = graph.run_to_completion(pool);
    CHECK(run.wait().ok());
    CHECK(run.report().nodes.size() == 1);
    CHECK(run.get(ok) == 2);
}

TEST(moved_from_compute_draft_reports_consumed_state) {
    GraphBuilder builder;
    auto root = builder.source<int>([](int& out) { out = 3; });
    auto other = builder.source<int>([](int& out) { out = 4; });
    auto draft = builder.compute<int>().depends_on(root);
    auto extended = std::move(draft).depends_on(other);
    CHECK_THROWS_AS((void)draft.then([](const int& a, int& out) { out = a; }),
                    InvalidBuilderState);
    auto combined = extended.then(
        [](const int& a, const int& b, int& out) { out = a + b; });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(1);
    Run run = graph.run_to_completion(pool);
    CHECK(run.wait().ok());
    CHECK(run.get(combined) == 7);
}

TEST(empty_std_function_callbacks_are_rejected_at_declaration) {
    GraphBuilder builder;
    std::function<void(int&)> empty_source;
    CHECK_THROWS_AS((void)builder.source<int>(empty_source),
                    std::invalid_argument);

    auto root = builder.source<int>([](int& out) { out = 1; });
    std::function<void(const int&, int&)> empty_compute;
    CHECK_THROWS_AS(
        (void)builder.compute<int>().depends_on(root, empty_compute),
        std::invalid_argument);

    // Rejected callbacks leave the builder usable and add no nodes.
    auto doubled = builder.compute<int>().depends_on(
        root, [](const int& in, int& out) { out = in * 2; });
    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(1);
    Run run = graph.run_to_completion(pool);
    CHECK(run.wait().ok());
    CHECK(run.get(root) == 1);
    CHECK(run.get(doubled) == 2);
}

TEST(compute_draft_outliving_builder_throws) {
    ComputeDraft<int, int> draft = [&] {
        GraphBuilder builder;
        auto data = builder.source<int>([](int& out) { out = 1; });
        return builder.compute<int>().depends_on(data);
    }();

    CHECK_THROWS_AS(
        (void)draft.then([](const int& value, int& out) { out = value + 1; }),
        InvalidBuilderState);
}

TEST(compute_spec_outliving_builder_throws) {
    struct Proxies {
        ComputeSpec<int> spec;
        SourceHandle<int> data;
    };
    Proxies proxies = [&] {
        GraphBuilder builder;
        auto data = builder.source<int>([](int& out) { out = 1; });
        auto spec = builder.compute<int>();
        return Proxies{spec, data};
    }();

    CHECK_THROWS_AS(
        (void)proxies.spec.depends_on(
            proxies.data, [](const int& value, int& out) { out = value + 1; }),
        InvalidBuilderState);
}

TEST(compute_proxy_after_consumed_build_throws) {
    GraphBuilder builder;
    auto data = builder.input<int>();
    auto spec = builder.compute<int>();
    auto draft = spec.depends_on(data);
    Graph graph = builder.build();
    (void)graph;

    CHECK_THROWS_AS(
        (void)spec.depends_on(
            data, [](const int& value, int& out) { out = value + 1; }),
        InvalidBuilderState);
    CHECK_THROWS_AS((void)spec.depends_on(data), InvalidBuilderState);
    CHECK_THROWS_AS((void)draft.depends_on(data), InvalidBuilderState);
    CHECK_THROWS_AS(
        (void)draft.then([](const int& value, int& out) { out = value + 1; }),
        InvalidBuilderState);
}
