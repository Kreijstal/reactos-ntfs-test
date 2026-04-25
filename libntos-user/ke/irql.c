#include <ntos_user.h>

static __thread KIRQL CurrentIrql = PASSIVE_LEVEL;

KIRQL
NTAPI
KeGetCurrentIrql(void)
{
    return CurrentIrql;
}

void
NTAPI
KeRaiseIrql(KIRQL NewIrql, PKIRQL OldIrql)
{
    if (OldIrql)
        *OldIrql = CurrentIrql;
    CurrentIrql = NewIrql;
}

void
NTAPI
KeLowerIrql(KIRQL NewIrql)
{
    CurrentIrql = NewIrql;
}
