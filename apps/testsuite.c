/* /Testsuite/panic.rvx - exercises the kernel panic screen on purpose.
 *
 * An RVEX executable has no privileges beyond the kernel API it imports, so
 * this does not corrupt memory or fault: it asks the kernel for a controlled
 * panic through rv_panic().  That makes it a safe way to check that the panic
 * screen, the register dump and the "restart to continue" path all work on a
 * machine that cannot be debugged over serial.
 *
 * Double-click it in Files (or run it from the Program Output window) and the
 * system stops on the panic screen with the message below.
 */

typedef unsigned int u32;

extern void rv_print(const char *s);
extern void rv_panic(const char *message);
extern u32 rv_tick_ms(void);

int _start(void)
{
    rv_print("testsuite: /Testsuite/panic.rvx\n");
    rv_print("testsuite: this executable intentionally panics the kernel\n");
    rv_print("testsuite: the screen shown next is the panic handler\n");
    rv_print("testsuite: panicking now...\n");

    rv_panic("Testsuite: deliberate kernel panic requested by "
             "/Testsuite/panic.rvx (not a hardware fault)");

    /* panic() does not return.  If it ever does, say so loudly. */
    rv_print("testsuite: panic returned unexpectedly\n");
    return 1;
}
