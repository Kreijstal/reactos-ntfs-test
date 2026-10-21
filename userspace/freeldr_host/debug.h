/* freeldr_host: <debug.h> for freeldr sources built on the host. */
#pragma once
#include <stdio.h>
#define DBG_DEFAULT_CHANNEL(ch)
#define TRACE(...) do { if (FreeldrHostTrace) fprintf(stderr, __VA_ARGS__); } while (0)
#define WARN(...)  fprintf(stderr, __VA_ARGS__)
#define ERR(...)   fprintf(stderr, __VA_ARGS__)
extern int FreeldrHostTrace;
