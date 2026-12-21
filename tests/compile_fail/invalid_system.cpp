// Compile-fail test: adding a system that omits explicit Reads/Writes declarations.
#include <ekit/ekit.hpp>

struct InvalidSystemWithoutDependencies {
    void Execute(ekit::World&) {}
};

int main() {
    ekit::Scheduler scheduler(1);
    scheduler.AddSystem(InvalidSystemWithoutDependencies{});
    return 0;
}
