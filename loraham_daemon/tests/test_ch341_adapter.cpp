/*
 * ch341_adapter.c on its own: what loraham_ch341_open() does with the library.
 *
 * The adapter is built only into lib/libloraham-ch341.so and needs the pine64
 * library, which needs libusb -- neither is in the lanes. So this test
 * compiles the REAL ch341_adapter.c at run time with the system C compiler
 * against a stub libpinedio-usb (same header name, the API subset the adapter
 * uses) whose results the test controls and whose calls it counts, plus a
 * small C driver that calls the adapter and prints what happened.
 *
 * What it shows: open succeeds and marks D3/D5 as outputs with chip select
 * left to the caller; if either pin-mode call fails, open returns NULL after
 * pinedio_deinit() -- no device that would break SPI is handed out; a failed
 * pinedio_init() returns NULL without a deinit (nothing was opened); close
 * runs pinedio_deinit() once. Built a second time against a stub with
 * pinedio_init_at_port (PINEDIO_HAS_INIT_AT_PORT): loraham_ch341_open_port
 * opens by that port with the same settings; without it the symbol is absent.
 */

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include <limits.h>
#include <sys/wait.h>
#include <unistd.h>

static int g_ok = 0;
static int g_fail = 0;

static void expect(const char *name, bool cond)
{
    if (cond) {
        g_ok++;
        printf("[ OK ] %s\n", name);
    } else {
        g_fail++;
        printf("[FAIL] %s\n", name);
    }
}

static std::string g_tmp;

static void write_file(const std::string &path, const char *text)
{
    FILE *f = fopen(path.c_str(), "w");
    fputs(text, f);
    fclose(f);
}

static std::string read_file(const std::string &path)
{
    std::string text;
    FILE *f = fopen(path.c_str(), "r");
    char buf[4096];
    size_t n;
    while (f && (n = fread(buf, 1, sizeof(buf), f)) > 0)
        text.append(buf, n);
    if (f)
        fclose(f);
    return text;
}

static const char *STUB_H =
    "#include <stdint.h>\n#include <stdbool.h>\n#include <libusb-1.0/libusb.h>\n"
    "enum pinedio_int_pin { PINEDIO_PIN_D0, PINEDIO_INT_PIN_MAX = 11 };\n"
    "enum pinedio_int_mode { PINEDIO_INT_MODE_RISING = 1, PINEDIO_INT_MODE_FALLING = 2 };\n"
    "enum pinedio_option { PINEDIO_OPTION_AUTO_CS, PINEDIO_OPTION_SEARCH_SERIAL,"
    " PINEDIO_OPTION_VID, PINEDIO_OPTION_PID, PINEDIO_OPTION_MAX };\n"
    "struct pinedio_inst { libusb_device_handle *handle; void *transfer_out; bool in_error;"
    " uint32_t options[PINEDIO_OPTION_MAX]; char serial_number[9]; };\n"
    "int32_t pinedio_init(struct pinedio_inst *i, void *d);\n"
    "int32_t pinedio_set_option(struct pinedio_inst *i, enum pinedio_option o, uint32_t v);\n"
    "int32_t pinedio_set_pin_mode(struct pinedio_inst *i, uint32_t p, uint32_t m);\n"
    "int32_t pinedio_digital_write(struct pinedio_inst *i, uint32_t p, bool a);\n"
    "int32_t pinedio_digital_read(struct pinedio_inst *i, uint32_t p);\n"
    "int32_t pinedio_get_irq_state(struct pinedio_inst *i, uint32_t p);\n"
    "int32_t pinedio_transceive(struct pinedio_inst *i, uint8_t *w, uint8_t *r, uint32_t n);\n"
    "int32_t pinedio_attach_interrupt(struct pinedio_inst *i, enum pinedio_int_pin p,"
    " enum pinedio_int_mode m, void (*cb)(void));\n"
    "int32_t pinedio_deattach_interrupt(struct pinedio_inst *i, enum pinedio_int_pin p);\n"
    "int32_t pinedio_deinit(struct pinedio_inst *i);\n"
    "void pinedio_seed_pin_state(uint16_t mode_bits, uint16_t state_bits);\n";

/* The stub: STUB_INIT_FAIL makes init fail, STUB_FAIL_PIN=<n> makes the
 * pin-mode call for pin n fail. It records every pin mode, counts deinit, and
 * counts every pinedio_digital_write() call with its pin and level (the one
 * init makes itself and any the adapter makes) and every pin-mode call. */
static const char *STUB_C =
    "#include \"libpinedio-usb.h\"\n#include <stdlib.h>\n#include <stdio.h>\n"
    /* Linked with --wrap=free: g_freed counts the adapter's free() of the last instance. */
    "void __real_free(void *p);\nstatic void *g_inst;\nint g_freed;\n"
    "void __wrap_free(void *p) { if (p && p == g_inst) g_freed++; __real_free(p); }\n"
    "int g_inits, g_deinits, g_mode[8] = {-1,-1,-1,-1,-1,-1,-1,-1};\n"
    "int g_pin_writes, g_spi, g_last_mode = -1, g_last_state = -1, g_write_pin = -1, g_write_level = -1, g_pin_modes;\n"
    "uint16_t pinedio_d_mode, pinedio_d_state;\n"
    "static libusb_device_handle *g_h = (libusb_device_handle *)&g_inits;\n"
    "int32_t pinedio_digital_write(struct pinedio_inst *i, uint32_t p, bool a) { (void)i; g_pin_writes++;"
    " g_write_pin = (int)p; g_write_level = a ? 1 : 0;"
    " if (a) pinedio_d_state |= (uint16_t)(1u << p); else pinedio_d_state &= (uint16_t)~(1u << p); return 0; }\n"
    "int32_t pinedio_init(struct pinedio_inst *i, void *d) { (void)d; g_inits++; g_inst = i;"
    " if (getenv(\"STUB_INIT_FAIL_EARLY\")) return -1;"      /* before libusb_init: no reference */
    " libusb_init(NULL);"
    " if (getenv(\"STUB_INIT_FAIL\")) return -2;"            /* no device: reference held */
    " if (getenv(\"STUB_ALLOC_FAIL\")) { i->handle = NULL; return 0; }"   /* deinit + 0 (older library) */
    " if (getenv(\"STUB_ALLOC_FAIL3\")) { i->handle = NULL; return -3; }"  /* a transfer or the worker: reference held */
    " if (getenv(\"STUB_INIT_KEPT\")) return -4;"
    " i->handle = g_h; i->transfer_out = getenv(\"STUB_NO_TRANSFER\") ? NULL : (void *)g_h;"
    /* pinedio_init ends with pinedio_set_cs(inst, false) (:318) =
     * pinedio_digital_write(0, false) (:371-373): one pin write of the
     * process-wide globals, state bit 0 (D0) cleared, direction as it is
     * (:350-360). */
    " pinedio_digital_write(i, 0, false);"
    " g_last_mode = pinedio_d_mode; g_last_state = pinedio_d_state; return 0; }\n"
    "int32_t pinedio_set_option(struct pinedio_inst *i, enum pinedio_option o, uint32_t v)"
    " { i->options[o] = v; return 0; }\n"
    "int32_t pinedio_set_pin_mode(struct pinedio_inst *i, uint32_t p, uint32_t m) { (void)i; g_pin_modes++;"
    " const char *f = getenv(\"STUB_FAIL_PIN\"); if (f && (uint32_t)atoi(f) == p) return -1;"
    " if (p < 8) g_mode[p] = (int)m;"
    " if (m == 1) pinedio_d_mode |= (uint16_t)(1u << p); else pinedio_d_mode &= (uint16_t)~(1u << p);"  /* :331-335 */
    " return 0; }\n"
    "int g_d_reads = 0, g_d_read_pin = -1, g_irq_reads = 0, g_irq_pin = -1;\n"
    "int32_t pinedio_digital_read(struct pinedio_inst *i, uint32_t p) { (void)i; g_d_reads++; g_d_read_pin = (int)p;"
    " return 0; }\n"
    /* The status bits: bit 11 (SLCT) set, every other bit clear. */
    "int32_t pinedio_get_irq_state(struct pinedio_inst *i, uint32_t p) { (void)i; g_irq_reads++; g_irq_pin = (int)p;"
    " return p == 11 ? 1 : 0; }\n"
    "int32_t pinedio_transceive(struct pinedio_inst *i, uint8_t *w, uint8_t *r, uint32_t n)"
    " { (void)i; (void)w; (void)r; (void)n; g_spi++; return 0; }\n"
    "int32_t pinedio_attach_interrupt(struct pinedio_inst *i, enum pinedio_int_pin p,"
    " enum pinedio_int_mode m, void (*cb)(void)) { (void)i; (void)p; (void)m; (void)cb; return 0; }\n"
    "int32_t pinedio_deattach_interrupt(struct pinedio_inst *i, enum pinedio_int_pin p) { (void)i; (void)p; return 0; }\n"
    /* STUB_DEINIT_REFUSE: deinit refuses (-1, as when called from a poll callback) and releases nothing */
    "int32_t pinedio_deinit(struct pinedio_inst *i) { g_deinits++; if (getenv(\"STUB_DEINIT_REFUSE\")) return -1;"
    " i->handle = NULL; return 0; }\n"
    "void pinedio_seed_pin_state(uint16_t m, uint16_t s) { pinedio_d_mode |= m; pinedio_d_state |= s; }\n"
    /* the library's diagnostic entry (libpinedio-usb-diag.h): recorded, written nowhere. Its stderr rules are
     * the library's own tests' (tests/test_poll_worker.c S37, S39); here only the wiring. */
    "#include <stdarg.h>\n#include <stdio.h>\n"
    "int g_diag_calls; char g_diag_line[256];\n"
    "void pinedio_diag_printf(const char *f, ...) { va_list ap; va_start(ap, f); g_diag_calls++;"
    " vsnprintf(g_diag_line, sizeof(g_diag_line), f, ap); va_end(ap); }\n";
static const char *STUB_DIAG_H =
    "void pinedio_diag_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));\n";

/* The library with the open by port: the header's addition and the stub's
 * pinedio_init_at_port, which records its port and options, then does what
 * pinedio_init does. */
static const char *STUB_PORT_H =
    "#define PINEDIO_HAS_INIT_AT_PORT 1\n"
    "int32_t pinedio_init_at_port(struct pinedio_inst *i, void *d, const char *p);\n";
static const char *STUB_PORT_C =
    "#include \"libpinedio-usb.h\"\n#include <stdio.h>\n"
    "char g_init_port[32] = \"none\"; int g_port_inits; unsigned g_port_vid, g_port_serial_opt;\n"
    "int32_t pinedio_init_at_port(struct pinedio_inst *i, void *d, const char *p) { g_port_inits++;"
    " snprintf(g_init_port, sizeof(g_init_port), \"%s\", p ? p : \"(null)\");"
    " g_port_vid = i->options[PINEDIO_OPTION_VID]; g_port_serial_opt = i->options[PINEDIO_OPTION_SEARCH_SERIAL];"
    " return pinedio_init(i, d); }\n";

/* The driver: open, report, close when open succeeded, report again.
 * DRIVER_WALK: a Rule B walk -- seed, open three sticks held at once, report
 * the pins, close all; three cycles, the references after each. */
static const char *DRIVER_C =
    "#include <errno.h>\n#include <stdio.h>\n#include <stdlib.h>\n#include \"ch341_adapter.h\"\n"
    "extern int g_inits, g_deinits, g_mode[8], g_freed, stub_default_refs;\n"
    "extern int g_pin_writes, g_spi, g_last_mode, g_last_state, g_write_pin, g_write_level, g_pin_modes;\n"
    "extern int g_d_reads, g_d_read_pin, g_irq_reads, g_irq_pin;\n"
    "extern int g_diag_calls; extern char g_diag_line[];\n"
    "#include <stdint.h>\nextern uint16_t pinedio_d_mode, pinedio_d_state;\n"
    "struct pinedio_inst;\n"
    "extern loraham_ch341 *loraham_ch341_open_port(uint16_t, uint16_t, const char *) __attribute__((weak));\n"
    "extern char g_init_port[] __attribute__((weak));\n"
    "extern int g_port_inits __attribute__((weak));\n"
    "extern unsigned g_port_vid __attribute__((weak)), g_port_serial_opt __attribute__((weak));\n"
    "int main(void) {\n"
    "  if (getenv(\"DRIVER_PORT\")) {\n"
    "    if (!loraham_ch341_open_port) { printf(\"has_port=0\\n\"); return 0; }\n"
    "    loraham_ch341 *d = loraham_ch341_open_port(0x1A86, 0x5512, \"1-3\");\n"
    "    printf(\"has_port=1 open=%s port=%s portinits=%d vid=%u serialopt=%u mode3=%d mode5=%d\\n\","
    " d ? \"dev\" : \"null\", g_init_port, g_port_inits, g_port_vid, g_port_serial_opt, g_mode[3], g_mode[5]);\n"
    "    if (d) loraham_ch341_close(d);\n"
    "    int i0 = g_inits;\n"
    "    loraham_ch341 *e = loraham_ch341_open_port(0x1A86, 0x5512, \"\"), *n = loraham_ch341_open_port(0x1A86, 0x5512, NULL);\n"
    "    printf(\"empty=%s null=%s inits-for-those=%d\\n\", e ? \"dev\" : \"null\", n ? \"dev\" : \"null\", g_inits - i0);\n"
    "    loraham_ch341 *p = loraham_ch341_open(0x1A86, 0x5512, NULL);\n"
    "    printf(\"plain=%s plainport=%s\\n\", p ? \"dev\" : \"null\", g_init_port);\n"
    "    if (p) loraham_ch341_close(p);\n"
    "    printf(\"refs=%d\\n\", stub_default_refs);\n"
    "    return 0;\n"
    "  }\n"
    "  if (getenv(\"DRIVER_PINS\")) {\n"
    "    loraham_ch341 *d = loraham_ch341_open(0x1A86, 0x5512, NULL);\n"
    "    int pm0 = g_pin_modes, w0 = g_pin_writes;\n"
    "    int in11 = loraham_ch341_pin_mode(d, 11, 0), out11 = loraham_ch341_pin_mode(d, 11, 1);\n"
    "    int wr11 = loraham_ch341_digital_write(d, 11, 1);\n"
    "    int r11 = loraham_ch341_digital_read(d, 11), irq11 = g_irq_pin, d11 = g_d_reads;\n"
    "    int r10 = loraham_ch341_digital_read(d, 10);\n"
    "    int r24 = loraham_ch341_digital_read(d, 24);\n"
    "    int r4 = loraham_ch341_digital_read(d, 4);\n"
    "    printf(\"in11=%d out11=%d wr11=%d pinmodes=%d writes=%d r11=%d irq11=%d dreads-at-11=%d r10=%d r24=%d"
    " r4=%d dpin=%d irqreads=%d\\n\", in11, out11, wr11, g_pin_modes - pm0, g_pin_writes - w0, r11, irq11, d11,"
    " r10, r24, r4, g_d_read_pin, g_irq_reads);\n"
    "    loraham_ch341_close(d);\n"
    "    return 0;\n"
    "  }\n"
    "  if (getenv(\"DRIVER_WALK\")) {\n"
    "    for (int c = 0; c < 3; c++) {\n"
    "      loraham_ch341 *h[3]; int w0 = g_pin_writes;\n"
    "      for (int k = 0; k < 3; k++) { loraham_ch341_seed_idle(); h[k] = loraham_ch341_open(0x1A86, 0x5512, NULL); }\n"
    "      printf(\"cycle=%d held=%d writes=%d mode=%d state=%d spi=%d refs-held=%d\\n\", c,"
    " (h[0] && h[1] && h[2]) ? 3 : 0, g_pin_writes - w0, g_last_mode, g_last_state, g_spi, stub_default_refs);\n"
    "      int w1 = g_pin_writes, pm1 = g_pin_modes; uint16_t dm1 = pinedio_d_mode, ds1 = pinedio_d_state;\n"
    "      for (int k = 0; k < 3; k++) loraham_ch341_close(h[k]);\n"
    "      printf(\"cycle=%d released writes-on-release=%d refs=%d\\n\", c, g_pin_writes - w1, stub_default_refs);\n"
    "      if (g_pin_writes != w1) printf(\"cycle=%d release wrote pin %d level %d\\n\", c, g_write_pin, g_write_level);\n"
    "      printf(\"cycle=%d release pins mode-same=%d state-same=%d pinmodes-on-release=%d\\n\", c,"
    " pinedio_d_mode == dm1, pinedio_d_state == ds1, g_pin_modes - pm1);\n"
    "    }\n"
    "    return 0;\n"
    "  }\n"
    "  errno = 0;\n"
    "  loraham_ch341 *d = loraham_ch341_open(0x1A86, 0x5512, NULL);\n"
    "  int stays = errno == ENOTRECOVERABLE;\n"
    "  printf(\"open=%s inits=%d deinits=%d mode3=%d mode5=%d stays=%d\\n\", d ? \"dev\" : \"null\","
    " g_inits, g_deinits, g_mode[3], g_mode[5], stays);\n"
    "  if (d) { int crc = loraham_ch341_close(d); printf(\"after-close rc=%d deinits=%d diag-calls=%d diag=%s\", crc,"
    " g_deinits, g_diag_calls, g_diag_calls ? g_diag_line : \"-\\n\"); }\n"
    "  printf(\"freed=%d refs=%d\\n\", g_freed, stub_default_refs);\n"
    "  return 0;\n}\n";

static std::string run_driver(const char *env, const char *bin = "driver")
{
    std::string out = g_tmp + "/out.txt";
    std::string cmd = std::string(env) + " '" + g_tmp + "/" + bin + "' > '" + out + "' 2>&1";
    int rc = system(cmd.c_str());
    (void)rc;
    std::string text;
    FILE *f = fopen(out.c_str(), "r");
    char line[256];
    while (f && fgets(line, sizeof(line), f))
        text += line;
    if (f)
        fclose(f);
    printf("       %s -> %s", env[0] ? env : "(no fault)", text.c_str());
    return text;
}

int main(void)
{
    char exe[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n <= 0)
        return 1;
    exe[n] = '\0';
    std::string src_dir = std::string(exe, strrchr(exe, '/') - exe) + "/..";

    char tmpl[] = "/tmp/loraham-ch341-adapter.XXXXXX";
    if (!mkdtemp(tmpl))
        return 1;
    g_tmp = tmpl;

    write_file(g_tmp + "/libpinedio-usb.h", STUB_H);
    write_file(g_tmp + "/libpinedio-usb-diag.h", STUB_DIAG_H);
    write_file(g_tmp + "/stub.c", STUB_C);
    write_file(g_tmp + "/driver.c", DRIVER_C);
    std::string stub_dir = src_dir + "/tests/fakes/stub_libusb";
    std::string cc = "cc -std=gnu11 -Wall -Wextra -Wl,--wrap=free -I'" + g_tmp + "' -I'" + stub_dir + "' -I'" + src_dir +
                     "' -DLORAHAM_CH341_PIN='\"stub\"' -o '" + g_tmp + "/driver' '" + g_tmp +
                     "/driver.c' '" + g_tmp + "/stub.c' '" + stub_dir + "/libusb_stub.c' '" +
                     src_dir + "/ch341_adapter.c'";
    expect("the real ch341_adapter.c builds against the stub", system(cc.c_str()) == 0);

    /* The status bits (INT# 10, SLCT 11: the PINE64's DIO1 and BUSY) are inputs of the input word, never D-lines:
     * a pin mode of one is an input already (no library call), an output or a write is refused, and a read goes
     * through pinedio_get_irq_state; a D-line read stays pinedio_digital_read; past bit 23 nothing is read. */
    std::string pins = run_driver("DRIVER_PINS=1");
    expect("status bit 11: input mode accepted without a library call, output refused",
           pins.find("in11=0 out11=-1 ") != std::string::npos && pins.find(" pinmodes=0 ") != std::string::npos);
    expect("status bit 11: a write refused, nothing written",
           pins.find(" wr11=-1 ") != std::string::npos && pins.find(" writes=0 ") != std::string::npos);
    expect("status bit 11 read through the input word (SLCT high)",
           pins.find(" r11=1 irq11=11 dreads-at-11=0 ") != std::string::npos);
    expect("status bit 10 read through the input word (INT# low)", pins.find(" r10=0 ") != std::string::npos);
    expect("past the input word: refused", pins.find(" r24=-1 ") != std::string::npos);
    expect("a D-line read stays the D-line read",
           pins.find(" r4=0 dpin=4 irqreads=2") != std::string::npos);

    std::string ok = run_driver("");
    expect("no fault: open returns a device", ok.find("open=dev") != std::string::npos);
    expect("no fault: D3 and D5 set as outputs",
           ok.find("mode3=1 mode5=1") != std::string::npos);
    expect("no fault: nothing deinitialised while open", ok.find("open=dev inits=1 deinits=0") == 0);
    expect("no fault: close deinitialises once", ok.find("deinits=1 diag") != std::string::npos);
    expect("no fault: close returns 0", ok.find("after-close rc=0 ") != std::string::npos);
    expect("no fault: the close writes no line", ok.find("diag-calls=0 diag=-") != std::string::npos);
    expect("no fault: open + close leave no libusb reference", ok.find("refs=0") != std::string::npos);

    std::string f3 = run_driver("STUB_FAIL_PIN=3");
    expect("D3 pin mode fails: open returns NULL", f3.find("open=null") == 0);
    expect("D3 pin mode fails: deinitialised inside open, before it returns",
           f3.find("open=null inits=1 deinits=1") == 0);

    std::string f5 = run_driver("STUB_FAIL_PIN=5");
    expect("D5 pin mode fails: open returns NULL", f5.find("open=null") == 0);
    expect("D5 pin mode fails: deinitialised inside open, before it returns",
           f5.find("open=null inits=1 deinits=1") == 0);

    std::string fi = run_driver("STUB_INIT_FAIL=1");
    expect("init fails: open returns NULL", fi.find("open=null") == 0);
    expect("init fails: nothing to deinitialise", fi.find("open=null inits=1 deinits=0") == 0);
    expect("init -2 (no device): its libusb reference released", fi.find("refs=0") != std::string::npos);

    std::string fe = run_driver("STUB_INIT_FAIL_EARLY=1");
    expect("init -1: open returns NULL", fe.find("open=null") == 0);
    expect("init -1: no reference was taken, none released", fe.find("refs=0") != std::string::npos);

    std::string fa = run_driver("STUB_ALLOC_FAIL=1");
    expect("init 0 with a NULL handle (allocation failure): open returns NULL", fa.find("open=null") == 0);
    expect("init 0 with a NULL handle: its libusb reference released", fa.find("refs=0") != std::string::npos);

    std::string fa3 = run_driver("STUB_ALLOC_FAIL3=1");
    expect("init -3 (a transfer or the poll worker): open returns NULL", fa3.find("open=null") == 0);
    expect("init -3: its libusb reference released", fa3.find("refs=0") != std::string::npos);

    std::string fk = run_driver("STUB_INIT_KEPT=1");
    expect("init -4 (a transfer still outstanding): open returns NULL", fk.find("open=null") == 0);
    expect("init -4: the libusb reference is kept", fk.find("refs=1") != std::string::npos);
    expect("init -4: the memory is not freed", fk.find("freed=0 ") != std::string::npos);
    expect("init -4: errno says that the stick stays claimed", fk.find(" stays=1\n") != std::string::npos);
    for (const std::string &undone : { f3, fi, fe, fa, fa3 })
        expect("another failed open, undone: the memory is freed, errno does not say that it stays",
               undone.find(" stays=0\n") != std::string::npos && undone.find("freed=1 ") != std::string::npos);

    /* A close the library refuses (called on its poll worker): nothing is
     * released, the libusb reference stays, the stick is not freed. */
    std::string fr = run_driver("STUB_DEINIT_REFUSE=1");
    expect("close refused by deinit: deinit asked once", fr.find("deinits=1 diag") != std::string::npos);
    expect("close refused by deinit: close returns -1 (the daemon keeps it as kept)",
           fr.find("after-close rc=-1 ") != std::string::npos);
    expect("close refused by deinit: the libusb reference is kept (no libusb_exit, no free)",
           fr.find("freed=0 refs=1") != std::string::npos);
    /* The refusal line goes through the library's diagnostic entry (gate 2 G2-DAEMON142-D: one implementation of
     * the stderr rules, tested in the library), once, with its text; a close that is not refused writes none. */
    expect("close refused by deinit: one line through the library's diagnostic entry",
           fr.find("diag-calls=1 diag=[CH341] close refused by the USB library (deinit -1): the stick stays open\n")
               != std::string::npos);

    std::string fpr = run_driver("STUB_FAIL_PIN=3 STUB_DEINIT_REFUSE=1");
    expect("pin mode fails and deinit refuses: open returns NULL", fpr.find("open=null") == 0);
    expect("pin mode fails and deinit refuses: nothing freed, the libusb reference kept",
           fpr.find("freed=0 refs=1") != std::string::npos);
    expect("pin mode fails and deinit refuses: errno says that the stick stays claimed",
           fpr.find(" stays=1\n") != std::string::npos);

    std::string ft = run_driver("STUB_NO_TRANSFER=1");
    expect("init 0 with transfer_out NULL: open returns NULL", ft.find("open=null") == 0);
    expect("init 0 with transfer_out NULL: its libusb reference released", ft.find("refs=0") != std::string::npos);

    /* A Rule B walk: RESET (D2) an output and high, D0 (NSS) low after each
     * open's one pin write; no SPI to a held stick; release writes no pin
     * (CS not restored); held references balanced over three cycles. */
    std::string fw = run_driver("DRIVER_WALK=1");
    expect("walk: three sticks held at once", fw.find("cycle=0 held=3") != std::string::npos);
    expect("walk: one pin write per attempt", fw.find("held=3 writes=3 ") != std::string::npos);
    /* mode 44 = D2 (seeded) + D3/D5 (the adapter's pin modes from the first
     * open); state 4 = D2 high, D0 low. */
    expect("walk: RESET (D2) an output and high, the D0 state bit low (mode=44 state=4)",
           fw.find("mode=44 state=4 ") != std::string::npos);
    expect("walk: no SPI transfer to a held stick", fw.find("spi=0") != std::string::npos);
    expect("walk: three references while three are held", fw.find("refs-held=3") != std::string::npos);
    expect("walk: release writes no pin (CS not restored)",
           fw.find("writes-on-release=1") == std::string::npos && fw.find("writes-on-release=0") != std::string::npos);
    expect("walk: references balanced after each of three cycles",
           fw.find("cycle=0 released writes-on-release=0 refs=0") != std::string::npos &&
           fw.find("cycle=1 released writes-on-release=0 refs=0") != std::string::npos &&
           fw.find("cycle=2 released writes-on-release=0 refs=0") != std::string::npos);
    expect("walk: release leaves the pin modes, the pin state and the pin-mode calls as they were",
           fw.find("cycle=0 release pins mode-same=1 state-same=1 pinmodes-on-release=0") != std::string::npos &&
           fw.find("cycle=1 release pins mode-same=1 state-same=1 pinmodes-on-release=0") != std::string::npos &&
           fw.find("cycle=2 release pins mode-same=1 state-same=1 pinmodes-on-release=0") != std::string::npos);

    /* The instrument sees every way a release could touch the pins: the same
     * walk against copies of the adapter whose close, before deinit, writes
     * one pin, sets one pin mode, or sets a pin state bit directly. */
    std::string src = read_file(src_dir + "/ch341_adapter.c");
    const std::string at = "    if (pinedio_deinit(&dev->inst) != 0) {\n";
    expect("mutation: the adapter's close found", src.find(at) != std::string::npos);
    struct Mut { const char *name, *line, *seen1, *seen2; };
    const Mut muts[] = {
        { "a pin write on close", "    pinedio_digital_write(&dev->inst, 0, true);\n",
          "cycle=0 released writes-on-release=3 ", "cycle=0 release wrote pin 0 level 1" },
        { "a pin mode on close", "    pinedio_set_pin_mode(&dev->inst, 3, 0);\n",
          "cycle=0 release pins mode-same=0 state-same=1 pinmodes-on-release=3", "" },
        { "a direct pin state write on close", "    { extern uint16_t pinedio_d_state; pinedio_d_state |= 1u; }\n",
          "cycle=0 release pins mode-same=1 state-same=0 pinmodes-on-release=0", "" },
    };
    for (const Mut &m : muts) {
        std::string ms = src;
        size_t pos = ms.find(at);
        if (pos == std::string::npos)
            break;
        ms.insert(pos, m.line);
        write_file(g_tmp + "/adapter_mut.c", ms.c_str());
        std::string ccm = "cc -std=gnu11 -Wall -Wextra -Wl,--wrap=free -I'" + g_tmp + "' -I'" + stub_dir + "' -I'" + src_dir +
                          "' -DLORAHAM_CH341_PIN='\"stub\"' -o '" + g_tmp + "/driver_mut' '" + g_tmp +
                          "/driver.c' '" + g_tmp + "/stub.c' '" + stub_dir + "/libusb_stub.c' '" + g_tmp +
                          "/adapter_mut.c'";
        expect((std::string("mutation builds: ") + m.name).c_str(), system(ccm.c_str()) == 0);
        std::string fm = run_driver("DRIVER_WALK=1", "driver_mut");
        expect((std::string("mutation seen: ") + m.name).c_str(),
               fm.find(m.seen1) != std::string::npos && fm.find(m.seen2) != std::string::npos);
    }

    /* Without PINEDIO_HAS_INIT_AT_PORT (pine64's library): no open by port. */
    std::string np = run_driver("DRIVER_PORT=1");
    expect("a library without the open by port: loraham_ch341_open_port absent",
           np.find("has_port=0") != std::string::npos);

    /* With it: the same adapter built against the port stub. */
    {
        std::string pd = g_tmp + "/port";
        int mk = system(("mkdir -p '" + pd + "'").c_str());
        (void)mk;
        write_file(pd + "/libpinedio-usb.h", (std::string(STUB_H) + STUB_PORT_H).c_str());
        write_file(pd + "/libpinedio-usb-diag.h", STUB_DIAG_H);
        write_file(pd + "/port_stub.c", STUB_PORT_C);
        std::string ccp = "cc -std=gnu11 -Wall -Wextra -Wl,--wrap=free -I'" + pd + "' -I'" + stub_dir + "' -I'" + src_dir +
                          "' -DLORAHAM_CH341_PIN='\"stub\"' -o '" + g_tmp + "/driver_port' '" + g_tmp +
                          "/driver.c' '" + g_tmp + "/stub.c' '" + pd + "/port_stub.c' '" + stub_dir +
                          "/libusb_stub.c' '" + src_dir + "/ch341_adapter.c'";
        expect("the adapter builds against a library with the open by port", system(ccp.c_str()) == 0);
        std::string op = run_driver("DRIVER_PORT=1", "driver_port");
        expect("open by port: a device, through pinedio_init_at_port with that port",
               op.find("has_port=1 open=dev port=1-3 portinits=1 ") != std::string::npos);
        expect("open by port: the VID set, no serial search",
               op.find(" vid=6790 serialopt=0 ") != std::string::npos);
        expect("open by port: D3 and D5 outputs, as the plain open",
               op.find(" mode3=1 mode5=1") != std::string::npos);
        expect("open by port: an empty or NULL port opens nothing (no init)",
               op.find("empty=null null=null inits-for-those=0") != std::string::npos);
        expect("the plain open goes through the same init with no port",
               op.find("plain=dev plainport=(null)") != std::string::npos);
        expect("open by port: every libusb reference released", op.find("refs=0") != std::string::npos);
    }

    std::string fp = run_driver("STUB_FAIL_PIN=3");
    expect("pin mode fails: the reference released after deinit", fp.find("refs=0") != std::string::npos);

    int rc = system(("rm -rf '" + g_tmp + "'").c_str());
    (void)rc;
    printf("\nSummary: ok=%d fail=%d\n", g_ok, g_fail);
    return g_fail ? 1 : 0;
}
