#include <stdlib.h>
#include <time.h>
#include <random>

#include "random.h"

static std::mt19937_64 random_engine;

void initRandom()
{
    setRandomSeed(static_cast<unsigned long long>(time(NULL)));
}

void setRandomSeed(unsigned long long seed)
{
    random_engine.seed(seed);
}

float random(float fmin, float fmax)
{
    return std::uniform_real_distribution<float>(fmin, fmax)(random_engine);
}

int irandom(int imin, int imax)
{
    return std::uniform_int_distribution<>(imin, imax)(random_engine);
}
