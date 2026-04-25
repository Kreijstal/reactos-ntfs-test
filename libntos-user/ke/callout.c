/*
 * User-mode callout (KiUserModeCallout / NtCallbackReturn) push/pop in
 * userspace. Mirrors the field-touch subset of
 * ntoskrnl/ke/amd64/usercall.c lines 174-183 (begin) and 387-396
 * (return) so the Win8 KTHREAD::CallbackStack <-> LegoData union alias
 * is exercised outside the kernel.
 *
 * The real kernel routines also dance with KTRAP_FRAME, the PCR's
 * Rsp0 / RspBase, NPX state and the user-mode dispatcher EIP/RIP; the
 * harness deliberately limits itself to the two fields the
 * KTHREAD-layout port actually moved (CallbackStack, InitialStack) so a
 * regression in the union alignment is the *only* thing that can make
 * these tests fail.
 */

#include <ntos_user.h>

void
NTAPI
KipBeginCallback(PKCALLOUT_FRAME Frame)
{
    PKTHREAD Thread = KeGetCurrentThread();

    /* Mirror KiUserModeCallout: stamp the magic, snapshot the prior
     * CallbackStack and InitialStack into the frame, then publish the
     * new top by writing Frame back into Thread->CallbackStack. The
     * field write below is the exact line that lands on LegoData at
     * NTDDI_WIN8 via the union alias. */
    Frame->Magic = KCALLOUT_FRAME_MAGIC;
    Frame->CallbackStack = (ULONG_PTR)Thread->CallbackStack;
    Frame->InitialStack = (ULONG_PTR)Thread->InitialStack;
    /* TrapFrame: the kernel saves CurrentThread->TrapFrame here; the
     * harness has no real trap frame, so we stamp the frame's own
     * address as a non-zero sentinel so a corrupted-frame test can
     * still distinguish "uninitialised" from "valid". */
    Frame->TrapFrame = (ULONG_PTR)Frame;

    /* Push: Thread now points at this frame. Re-reading
     * Thread->CallbackStack must yield Frame on every NTDDI gate. */
    Thread->CallbackStack = Frame;
}

NTSTATUS
NTAPI
KipReturnFromCallback(PKCALLOUT_FRAME Frame)
{
    PKTHREAD Thread = KeGetCurrentThread();

    /* LIFO discipline: only the topmost frame may be returned to.
     * Mirrors the implicit invariant in NtCallbackReturn — the kernel
     * never sees an out-of-order return because the user-mode side
     * cannot synthesise one without first corrupting the saved
     * KCALLOUT_FRAME. The harness checks it explicitly so a test can
     * fault-inject the violation. */
    if ((PVOID)Frame != Thread->CallbackStack)
        return STATUS_NO_CALLBACK_ACTIVE;

    /* Defensive shape check on the saved frame. Real NtCallbackReturn
     * trusts the assembly callout helper to land on a sane frame; the
     * harness exposes the check so a corrupted-Magic frame is a test
     * input, not an undefined-behaviour landmine. */
    if (Frame->Magic != KCALLOUT_FRAME_MAGIC)
        return STATUS_INVALID_PARAMETER;

    /* Pop: restore both saved fields in the same order the kernel
     * does (NtCallbackReturn writes InitialStack first, then
     * CallbackStack). The CallbackStack restore is the second
     * write that lands on LegoData via the WIN8 alias. */
    Thread->InitialStack = (PVOID)Frame->InitialStack;
    Thread->CallbackStack = (PVOID)Frame->CallbackStack;
    return STATUS_SUCCESS;
}
