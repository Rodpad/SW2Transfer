// A little memory set aside for the plugin's larger short-lived allocations.
#pragma once
#include <stddef.h>
namespace spare {
int used();      // how often it was needed
size_t peak();   // the most of it in use at once, in bytes
size_t largestFree();  // about how long the heap's longest free piece is (a power of two)
}
