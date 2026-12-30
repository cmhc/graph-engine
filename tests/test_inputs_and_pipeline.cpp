#include "test_harness.hpp"

using namespace graph;
using namespace test_support;
using namespace std::chrono_literals;

TEST(input_port_binding_and_defaults) {
    GraphBuilder builder;
    auto input = builder.input<InputNode>();
    auto rate = builder.input<double>(0.05);
    auto loaded = builder.source<int>([](int& out) { out = 7; });

    auto loan = builder.compute<double>().depends_on(
        input, rate, [](const InputNode& in, double factor, double& out) {
            double sum = 0.0;
            for (double v : in.id) {
                sum += v;
            }
            out = sum * factor;
        });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(2);

    // `input` is a required port: starting without a binding fails before any
    // node runs.
    CHECK_THROWS_AS(graph.start(pool), InputError);
    CHECK_THROWS_AS(graph.run_to_completion(pool), InputError);

    RunInputs inputs;
    CHECK(inputs.empty());
    inputs.bind(input, InputNode{{1, 2, 3, 4, 5}});
    CHECK(!inputs.empty());
    CHECK(inputs.size() == 1);
    RunInputs copy = inputs;

    Run first = graph.start(pool, std::move(copy));
    CHECK(first.get(input) == (InputNode{{1, 2, 3, 4, 5}}));
    CHECK(first.get(rate) == 0.05);
    CHECK(first.get(loaded) == 7);
    CHECK(first.get(loan) == 0.75);
    CHECK(first.wait().ok());

    // Binding a defaulted port overrides the build-time default for that run.
    RunInputs override_inputs;
    override_inputs.bind(input, InputNode{{10, 0, 0, 0, 0}});
    override_inputs.bind(rate, 0.1);
    Run second = graph.run_to_completion(pool, std::move(override_inputs));
    CHECK(second.wait().ok());
    CHECK(second.get(input) == (InputNode{{10, 0, 0, 0, 0}}));
    CHECK(second.get(rate) == 0.1);
    CHECK(second.get(loan) == 1.0);

    // The same graph can be run concurrently with different input values.
    RunInputs a_inputs;
    a_inputs.bind(input, InputNode{{10, 0, 0, 0, 0}});
    RunInputs b_inputs;
    b_inputs.bind(input, InputNode{{20, 0, 0, 0, 0}});
    b_inputs.bind(rate, 0.05);
    Run a = graph.start(pool, std::move(a_inputs));
    Run b = graph.start(pool, std::move(b_inputs));
    CHECK(a.get(loan) == 0.5);
    CHECK(b.get(loan) == 1.0);
    CHECK(a.get(input).id[0] == 10.0);
    CHECK(b.get(input).id[0] == 20.0);
    CHECK(a.wait().ok());
    CHECK(b.wait().ok());
}

TEST(input_port_with_embedded_lvalue_value) {
    GraphBuilder builder;

    InputNode input_data{};
    auto input = builder.input<InputNode>(input_data);
    auto deduced = builder.input(input_data);

    auto doubled = builder.compute<InputNode>().depends_on(
        input, [](const InputNode& in, InputNode& out) {
            out = in;
            for (double& v : out.id) {
                v *= 2;
            }
        });

    // The graph owns its copy; mutating the caller's object afterwards has no
    // effect on any run.
    input_data.id[0] = 999;

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(2);
    Run run = graph.run_to_completion(pool);
    CHECK(run.wait().ok());
    CHECK(run.get(input).id == (std::array<double, 5>{1, 2, 3, 4, 5}));
    CHECK(run.get(deduced).id == (std::array<double, 5>{1, 2, 3, 4, 5}));
    CHECK(run.get(doubled).id == (std::array<double, 5>{2, 4, 6, 8, 10}));
}

TEST(input_binding_errors) {
    GraphBuilder builder;
    auto required = builder.input<int>();

    std::atomic<int> compute_calls{0};
    auto doubled = builder.compute<int>().depends_on(
        required, [&compute_calls](const int& in, int& out) {
            compute_calls.fetch_add(1, std::memory_order_relaxed);
            out = in * 2;
        });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(2);

    // Missing required input: no node executes.
    CHECK_THROWS_AS(graph.start(pool), InputError);
    CHECK(compute_calls.load() == 0);

    // A default-constructed InputHandle belongs to no graph.
    {
        RunInputs inputs;
        inputs.bind(InputHandle<int>{}, 9);
        CHECK_THROWS_AS(graph.start(pool, std::move(inputs)), WrongGraphError);
        CHECK(compute_calls.load() == 0);
    }

    // Binding the same port twice is rejected.
    {
        RunInputs inputs;
        inputs.bind(required, 2);
        inputs.bind(required, 3);
        CHECK_THROWS_AS(graph.start(pool, std::move(inputs)), InputError);
        CHECK(compute_calls.load() == 0);
    }

    // Binding a handle from another graph is rejected.
    {
        GraphBuilder other_builder;
        auto other_input = other_builder.input<int>();
        Graph other_graph = other_builder.build();
        (void)other_graph;
        RunInputs inputs;
        inputs.bind(other_input, 4);
        CHECK_THROWS_AS(graph.start(pool, std::move(inputs)), WrongGraphError);
        CHECK(compute_calls.load() == 0);
    }

    RunInputs valid;
    valid.bind(required, 5);
    Run run = graph.run_to_completion(pool, std::move(valid));
    CHECK(run.wait().ok());
    CHECK(run.get(doubled) == 10);
    CHECK(compute_calls.load() == 1);
}

TEST(basic_pipeline_and_external_read) {
    GraphBuilder builder;
    std::atomic<int> sink_calls{0};

    auto input = builder.source<int>([](int& out, RunContext& ctx) {
        CHECK(ctx.kind() == NodeKind::Source);
        CHECK(!ctx.cancelled());
        out = 21;
    });

    auto doubled = builder.compute<int>().depends_on(
        input, [](const int& in, int& out, RunContext& ctx) {
            CHECK(ctx.kind() == NodeKind::Compute);
            out = in * 2;
        });

    auto plus_one = builder.compute<int>().depends_on(
        doubled, [](const int& in, int& out) { out = in + 1; });

    auto minus_one = builder.compute<int>().depends_on(
        doubled, [](const int& in, int& out) { out = in - 1; });

    auto sink = builder.compute<void>().depends_on(
        plus_one, [&sink_calls](const int& in, RunContext&) {
            CHECK(in == 43);
            sink_calls.fetch_add(1, std::memory_order_relaxed);
        });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(4);

    Run run = graph.start(pool);

    // Read an intermediate node while downstream work may still be running.
    const int& edges_value = run.get(plus_one);
    CHECK(edges_value == 43);
    CHECK(&run.get(plus_one) == &edges_value);
    CHECK(run.get(minus_one) == 41);
    CHECK(run.get(doubled) == 42);
    CHECK(run.get(input) == 21);

    RunReport report = run.wait();
    CHECK(report.ok());
    CHECK(report.nodes.size() == 5);
    CHECK(report.nodes[input.node()].kind == NodeKind::Source);
    CHECK(report.nodes[doubled.node()].kind == NodeKind::Compute);
    CHECK(report.nodes[sink.node()].kind == NodeKind::Compute);
    for (const NodeReport& node : report.nodes) {
        CHECK(node.state == NodeState::Succeeded);
    }
    CHECK(sink_calls.load() == 1);
    CHECK(run.done());
}

TEST(fanout_runs_once_and_shares_address) {
    GraphBuilder builder;
    std::atomic<int> upstream_runs{0};
    std::atomic<std::uintptr_t> address_a{0};
    std::atomic<std::uintptr_t> address_b{0};

    auto upstream = builder.source<int>(
        [&upstream_runs](int& out, RunContext&) {
            upstream_runs.fetch_add(1, std::memory_order_relaxed);
            out = 7;
        });

    auto a = builder.compute<std::uintptr_t>().depends_on(
        upstream, [&address_a](const int& in, std::uintptr_t& out) {
            address_a.store(reinterpret_cast<std::uintptr_t>(&in),
                            std::memory_order_relaxed);
            out = static_cast<std::uintptr_t>(in * 2);
        });

    auto b = builder.compute<std::uintptr_t>().depends_on(
        upstream, [&address_b](const int& in, std::uintptr_t& out) {
            address_b.store(reinterpret_cast<std::uintptr_t>(&in),
                            std::memory_order_relaxed);
            out = static_cast<std::uintptr_t>(in + 2);
        });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(2);
    Run run = graph.run_to_completion(pool);
    RunReport report = run.wait();

    CHECK(report.ok());
    CHECK(upstream_runs.load() == 1);
    CHECK(run.get(a) == 14);
    CHECK(run.get(b) == 9);
    CHECK(address_a.load() != 0);
    CHECK(address_a.load() == address_b.load());
    CHECK(address_a.load() ==
          reinterpret_cast<std::uintptr_t>(&run.get(upstream)));
}

TEST(compute_receives_const_reference_to_upstream) {
    GraphBuilder builder;
    auto input = builder.input<int>();
    std::atomic<std::uintptr_t> seen_input{0};
    std::atomic<std::uintptr_t> seen_pass{0};

    auto pass = builder.compute<int>().depends_on(
        input, [&seen_input](const int& in, int& out) {
            seen_input.store(reinterpret_cast<std::uintptr_t>(&in),
                             std::memory_order_relaxed);
            out = in;
        });
    auto inspect = builder.compute<int>().depends_on(
        pass, [&seen_pass](const int& in, int& out) {
            seen_pass.store(reinterpret_cast<std::uintptr_t>(&in),
                            std::memory_order_relaxed);
            out = in + 1;
        });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(2);
    RunInputs inputs;
    inputs.bind(input, 41);
    Run run = graph.run_to_completion(pool, std::move(inputs));

    CHECK(run.wait().ok());
    CHECK(seen_input.load() ==
          reinterpret_cast<std::uintptr_t>(&run.get(input)));
    CHECK(seen_pass.load() == reinterpret_cast<std::uintptr_t>(&run.get(pass)));
    CHECK(run.share(input).get() == &run.get(input));
    CHECK(run.share(pass).get() == &run.get(pass));
    CHECK(run.get(pass) == 41);
    CHECK(run.get(inspect) == 42);
}

TEST(move_only_output_and_input) {
    GraphBuilder builder;

    auto input = builder.source<MoveOnly>(
        [](MoveOnly& out, RunContext&) { out = MoveOnly(5); });
    auto doubled = builder.compute<int>().depends_on(
        input, [](const MoveOnly& in, int& out) { out = *in.value * 2; });

    auto port = builder.input<MoveOnly>();
    auto tripled = builder.compute<int>().depends_on(
        port, [](const MoveOnly& in, int& out) { out = *in.value * 3; });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(2);

    RunInputs inputs;
    inputs.bind(port, MoveOnly(4));
    Run run = graph.run_to_completion(pool, std::move(inputs));
    CHECK(run.wait().ok());
    CHECK(*run.share(input)->value == 5);
    CHECK(run.get(doubled) == 10);
    CHECK(*run.share(port)->value == 4);
    CHECK(run.get(tripled) == 12);

    GraphBuilder default_builder;
    auto default_port = default_builder.input<MoveOnly>(MoveOnly(6));
    auto times_two = default_builder.compute<int>().depends_on(
        default_port,
        [](const MoveOnly& in, int& out) { out = *in.value * 2; });
    Graph default_graph = default_builder.build();
    Run default_run = default_graph.run_to_completion(pool);
    CHECK(default_run.wait().ok());
    CHECK(default_run.get(times_two) == 12);
}

TEST(output_parameter_is_default_constructed_and_written_in_place) {
    struct Output {
        int kept = 7;
        int written = 0;
    };

    GraphBuilder builder;
    auto root = builder.source<int>([](int& out) { out = 3; });
    auto node = builder.compute<Output>().depends_on(
        root, [](const int& in, Output& out) { out.written = in * 2; });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(1);
    Run run = graph.run_to_completion(pool);
    CHECK(run.wait().ok());
    CHECK(run.get(node).kept == 7);
    CHECK(run.get(node).written == 6);
}

TEST(run_inputs_grows_past_inline_capacity_and_keeps_values) {
    GraphBuilder builder;
    std::array<InputHandle<int>, 9> ports;
    for (int i = 0; i < 9; ++i) {
        ports[static_cast<std::size_t>(i)] = builder.input<int>();
    }
    auto total = builder.compute<int>()
                     .depends_on(ports[0])
                     .depends_on(ports[1])
                     .depends_on(ports[2])
                     .depends_on(ports[3])
                     .depends_on(ports[4])
                     .depends_on(ports[5])
                     .depends_on(ports[6])
                     .depends_on(ports[7])
                     .depends_on(ports[8])
                     .then([](const int& a, const int& b, const int& c,
                              const int& d, const int& e, const int& f,
                              const int& g, const int& h, const int& i,
                              int& out) {
                         out = a + b + c + d + e + f + g + h + i;
                     });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(2);

    RunInputs inputs;
    for (int i = 0; i < 9; ++i) {
        inputs.bind(ports[static_cast<std::size_t>(i)], i + 1);
    }
    CHECK(inputs.size() == 9);

    RunInputs copied = inputs;
    RunInputs moved = std::move(inputs);
    CHECK(inputs.empty());
    CHECK(copied.size() == 9);
    CHECK(moved.size() == 9);

    RunInputs assigned;
    assigned = copied;
    CHECK(assigned.size() == 9);
    assigned = std::move(moved);
    CHECK(assigned.size() == 9);

    Run copy_run = graph.run_to_completion(pool, std::move(copied));
    CHECK(copy_run.wait().ok());
    CHECK(copy_run.get(total) == 45);

    Run assigned_run = graph.run_to_completion(pool, std::move(assigned));
    CHECK(assigned_run.wait().ok());
    CHECK(assigned_run.get(total) == 45);
}

TEST(input_binder_validates_large_binding_sets) {
    GraphBuilder builder;
    std::array<InputHandle<int>, 40> ports;
    for (int i = 0; i < 40; ++i) {
        ports[static_cast<std::size_t>(i)] = builder.input<int>();
    }
    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(2);

    // Force InputBinder's heap-backed path with a missing required port.
    {
        RunInputs inputs;
        for (int i = 0; i < 39; ++i) {
            inputs.bind(ports[static_cast<std::size_t>(i)], i);
        }
        CHECK_THROWS_AS(graph.start(pool, std::move(inputs)), InputError);
    }

    // Force the heap-backed path with a duplicated binding.
    {
        RunInputs inputs;
        for (int i = 0; i < 33; ++i) {
            inputs.bind(ports[static_cast<std::size_t>(i)], i);
        }
        inputs.bind(ports[0], 100);
        CHECK_THROWS_AS(graph.start(pool, std::move(inputs)), InputError);
    }

    RunInputs inputs;
    for (int i = 0; i < 40; ++i) {
        inputs.bind(ports[static_cast<std::size_t>(i)], i);
    }
    Run run = graph.run_to_completion(pool, std::move(inputs));
    CHECK(run.wait().ok());
    for (int i = 0; i < 40; ++i) {
        CHECK(run.get(ports[static_cast<std::size_t>(i)]) == i);
    }
}

TEST(single_binding_validation_covers_required_and_defaulted_ports) {
    GraphBuilder builder;
    auto required_a = builder.input<int>();
    auto required_b = builder.input<int>();
    auto defaulted = builder.input<int>(3);
    auto sum = builder.compute<int>().depends_on(
        required_a, required_b, defaulted,
        [](const int& a, const int& b, const int& c, int& out) {
            out = a + b + c;
        });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(2);

    // One binding for a defaulted port must still report the missing required
    // port (the single-binding validation fast path).
    {
        RunInputs inputs;
        inputs.bind(defaulted, 10);
        CHECK_THROWS_AS(graph.start(pool, std::move(inputs)), InputError);
    }
    // One binding for the second required port leaves the first missing.
    {
        RunInputs inputs;
        inputs.bind(required_b, 2);
        CHECK_THROWS_AS(graph.start(pool, std::move(inputs)), InputError);
    }
    // One binding for the first required port leaves the second missing.
    {
        RunInputs inputs;
        inputs.bind(required_a, 1);
        CHECK_THROWS_AS(graph.start(pool, std::move(inputs)), InputError);
    }
    // Binding every required port plus a defaulted override succeeds.
    {
        RunInputs inputs;
        inputs.bind(required_a, 1);
        inputs.bind(required_b, 2);
        inputs.bind(defaulted, 10);
        Run run = graph.run_to_completion(pool, std::move(inputs));
        CHECK(run.wait().ok());
        CHECK(run.get(sum) == 13);
    }
    // Binding only required ports keeps the build-time default.
    {
        RunInputs inputs;
        inputs.bind(required_a, 1);
        inputs.bind(required_b, 2);
        Run run = graph.run_to_completion(pool, std::move(inputs));
        CHECK(run.wait().ok());
        CHECK(run.get(sum) == 6);
    }
}

TEST(run_context_reports_node_and_location) {
    GraphBuilder builder;
    std::atomic<NodeId> observed_node{kInvalidNode};
    std::atomic<unsigned> observed_line{0};
    const int expected_line = __LINE__ + 1;
    auto node = builder.source<int>([&](int& out, RunContext& ctx) {
        observed_node.store(ctx.node(), std::memory_order_relaxed);
        observed_line.store(static_cast<unsigned>(ctx.location().line()),
                            std::memory_order_relaxed);
        out = 5;
    });
    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(1);
    Run run = graph.run_to_completion(pool);
    CHECK(run.wait().ok());
    CHECK(observed_node.load(std::memory_order_relaxed) == node.node());
    CHECK(observed_line.load(std::memory_order_relaxed) ==
          static_cast<unsigned>(expected_line));
}

TEST(two_dependency_draft_and_start_with_inputs_and_options) {
    GraphBuilder builder;
    auto input = builder.input<int>();
    auto factor = builder.source<int>([](int& out) { out = 3; });
    auto product = builder.compute<int>()
                       .depends_on(input, factor)
                       .then([](const int& a, const int& b, int& out) {
                           out = a * b;
                       });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(2);
    RunInputs inputs;
    inputs.bind(input, 4);
    RunOptions options;
    options.collect_timing = true;
    Run run = graph.start(pool, std::move(inputs), options);
    CHECK(run.get(product) == 12);
    RunReport report = run.wait();
    CHECK(report.ok());
    CHECK(report.nodes[product.node()].node_elapsed >=
          std::chrono::nanoseconds::zero());
}

TEST(callable_constraints_accept_functor_and_free_function) {
    struct Functor {
        int factor;
        void operator()(const int& in, int& out) const { out = in * factor; }
    };
    struct SourceFunctor {
        int value;
        void operator()(int& out, RunContext&) const { out = value; }
    };

    GraphBuilder builder;
    auto root = builder.source<int>(SourceFunctor{4});
    auto scaled = builder.compute<int>().depends_on(root, Functor{3});
    auto free_scaled = builder.compute<int>().depends_on(
        root, +[](const int& in, int& out) { out = in + 1; });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(1);
    Run run = graph.run_to_completion(pool);
    CHECK(run.wait().ok());
    CHECK(run.get(scaled) == 12);
    CHECK(run.get(free_scaled) == 5);
}
