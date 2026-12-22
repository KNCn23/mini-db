/* A simulated disk that can lose power or fail a single operation. */
#ifndef FAKE_FILE_H
#define FAKE_FILE_H

#include <stdint.h>

typedef enum { FAULT_NONE, FAULT_POWER, FAULT_ONCE } Fault;

void fake_reset(uint32_t seed);
void fake_arm(Fault kind, int after_ops); /* strikes at the after_ops-th operation from now */
int fake_struck(void);       /* operations that failed since arming */
int fake_power_is_off(void);
void fake_power_cycle(void); /* unsynced changes survive or vanish at random */
uint32_t fake_random(void);

#endif
