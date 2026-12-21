// Compile-fail test: registering a type that was not declared with EKIT_COMPONENT(T).
#include <ekit/ekit.hpp>

struct UndeclaredComponent {
    float x = 0.f;
    float y = 0.f;
};

int main() {
    ekit::World world;
    world.RegisterComponent<UndeclaredComponent>();
    return 0;
}
