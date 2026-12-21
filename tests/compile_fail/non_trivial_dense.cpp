// Compile-fail test: registering a non-trivially-copyable component in dense storage.
#include <ekit/ekit.hpp>

#include <string>

struct NonTrivialDenseComponent {
    std::string label;
    EKIT_COMPONENT(NonTrivialDenseComponent);
};

int main() {
    ekit::World world;
    world.RegisterComponent<NonTrivialDenseComponent>();
    return 0;
}
