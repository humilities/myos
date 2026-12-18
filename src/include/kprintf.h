#ifndef MYOS_KPRINTF_H
#define MYOS_KPRINTF_H

#include "types.h"

void kputs(const char *s);
int kprintf(const char *fmt, ...);
void panic(const char *fmt, ...) __attribute__((noreturn));

#endif /* MYOS_KPRINTF_H */
