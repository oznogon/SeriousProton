#ifndef RANDOM_H
#define RANDOM_H

void initRandom();

// Seed the shared RNG explicitly. Deterministic tests call this after engine
// construction so repeated runs produce identical scenario state.
void setRandomSeed(unsigned long long seed);

float random(float fmin, float fmax);

int irandom(int imin, int imax);

#endif//RANDOM_H
