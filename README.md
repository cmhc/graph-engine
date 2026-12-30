# graph-engine

A small C++20 graph execution engine for organizing computations as a directed acyclic graph and running them in parallel according to their dependencies.

- Supports external input ports, source nodes, and compute nodes.
- Build a graph once and run it many times with different inputs; concurrent runs are supported.
- Nodes are scheduled by dependency without a global barrier; failures, cancellation, and run reports are supported.
- No third-party runtime dependencies. Supports GCC and Clang on Linux and macOS.

## Build and test

With CMake:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

Or with the Makefile:

```sh
make test       # build and run tests
make examples   # build and run all examples
make bench      # build and run the benchmark
```

## Quick start

```cpp
#include "graph/graph.hpp"
#include <memory>
using namespace graph;

int main() {
    GraphBuilder builder;

    // External input, provided on each run
    auto input = builder.input<int>();

    // Compute node: write the result through the output parameter
    auto doubled = builder.compute<int>().depends_on(
        input, [](const int& x, int& out) {
            out = x * 2;
        });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(0);

    RunInputs inputs;
    inputs.bind(input, 21);

    Run run = graph.start(pool, std::move(inputs));
    int result = run.get(doubled);  // blocks until the node is ready
    run.wait();
}
```

See `examples/` for more usage:

- `examples/basic.cpp`: basic input, computation, and output
- `examples/per_run_inputs.cpp`: per-run inputs and concurrent runs
- `examples/fan_out.cpp`: parallel fan-out execution
- `examples/failure_handling.cpp`: failure policies and cancellation
