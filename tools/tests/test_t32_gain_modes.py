#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
Compile the gain code of the t32 gc6603 / sc630ai and the t32pro gc5613
drivers for the host and run every gain request of every mode.

Checked per mode, with the function the driver wires for it: a gain code is
written, the returned gain is a table entry not above the request, no read
passes the table end (an unreadable page follows it), for gc6603 the registers
set_expo writes are the row of the returned gain, and for sc630ai code and gain
are one row of the table of that mode. The modes run in order and then the
first one again, without a reset in between.

Run: python3 tools/tests/test_t32_gain_modes.py [root]
"""
import os
import re
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else
                       os.path.join(os.path.dirname(__file__), "..", ".."))

HEAD = r"""
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#define ISP_SUCCESS 0
#define ISP_ERROR(...) do { } while (0)
typedef unsigned int (*alloc_fn)(unsigned int, unsigned char, unsigned int *);
struct ctl { unsigned int value, max, min, apply_delay; };
struct tx_isp_sensor_attribute {
	struct ctl again, again_short;
	struct { alloc_fn alloc_again, alloc_again_short; } sensor_ctrl;
};
struct tx_isp_sensor_register_info { int default_boot; };
struct tx_isp_sensor { struct tx_isp_sensor_register_info info; };
struct tx_isp_subdev { struct tx_isp_sensor s; };
#define sd_to_sensor_device(sd) (&(sd)->s)
static unsigned char regs[65536];
/* copy of a table that ends where an unreadable page starts */
static void *guarded(const void *t, size_t n)
{
	size_t pg = sysconf(_SC_PAGESIZE), len = (n + pg - 1) / pg * pg;
	char *m = mmap(0, len + pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	mprotect(m + len, pg, PROT_NONE);
	return memcpy(m + len - n, t, n);
}
#define DRV_write(sd, r, v) ((void)(sd), regs[(r) & 0xffff] = (unsigned char)(v), 0)
"""


def func(src, name):
    """Text of one function, from its name line to the closing brace."""
    m = re.search(r"^[a-z][\w ]*\b%s\([^;{]*\)\s*\n\{.*?^\}" % name, src, re.S | re.M)
    if not m:
        raise SystemExit("function not found: " + name)
    return m[0]


def modes(src, drv):
    """Per case of setting_select: the assignments to the gain fields."""
    body = func(src, drv + "_setting_select")
    out = []
    for part in re.split(r"\n\s*case ", body)[1:]:
        part = part.split("break;")[0]
        part = re.sub(r"/\*.*?\*/", "", part, flags=re.S)
        keep = re.findall(r"%s_attr\.(?:again(?:_short)?\.(?:value|max|min)|"
                          r"sensor_ctrl\.alloc_again(?:_short)?)\s*=\s*\w+;" % drv, part)
        out.append((int(part.split(":")[0]), keep))
    return out


def program(path, drv):
    src = open(os.path.join(ROOT, path), encoding="utf-8").read().replace("\r\n", "\n")
    wdr = bool(re.search(r"^#define SENSOR_WDR_2_FRAME", src, re.M))
    code = [HEAD.replace("DRV", drv), "#define SENSOR_AGAIN_TABLE",
            "#define SENSOR_WDR_2_FRAME" if wdr else "",
            "struct tx_isp_sensor_attribute %s_attr;" % drv]
    code += re.findall(r"^struct again_lut\w* \{.*?^\};", src, re.S | re.M)
    tabs = re.findall(r"^(struct again_lut\w*) (\w+)\[\] = (\{.*?^\};)", src, re.S | re.M)
    for typ, name, rows in tabs:
        code.append("static %s %s_rows[] = %s\nstatic %s *%s;" % (typ, name, rows, typ, name))
        code.append("""static int is_%s(unsigned int r)
{
	unsigned int k;

	for (k = 0; k < sizeof(%s_rows) / sizeof(%s_rows[0]); k++)
		if (%s_rows[k].gain == r)
			return 1;
	return 0;
}""" % ((name,) * 4))
    entry = " || ".join("is_%s(r)" % n for _, n, _ in tabs)
    names = [n for n in dict.fromkeys(re.findall(r"\b(%s_alloc_again\w*)\(" % drv, src))
             if wdr or not n.endswith("_short")]
    code += [func(src, n) for n in names]
    if drv == "gc6603":
        code.append(func(src, "gc6603_set_expo"))
    m = re.search(r"^struct tx_isp_sensor_attribute %s_attr = \{.*?^\};" % drv, src, re.S | re.M)
    wired = dict(re.findall(r"\.sensor_ctrl\.(alloc_again(?:_short)?)\s*=\s*(\w+)", m[0]))
    code.append("int main(void)\n{\n\tint bad = 0; unsigned int g, r, c;\n\n\tsetvbuf(stdout, 0, _IONBF, 0);")
    code += ["\t%s = guarded(%s_rows, sizeof(%s_rows));" % (n, n, n) for _, n, _ in tabs]
    code.append("\t%s_attr.sensor_ctrl.alloc_again = %s;" % (drv, wired["alloc_again"]))
    if wdr:
        code.append("\t%s_attr.sensor_ctrl.alloc_again_short = %s;"
                    % (drv, wired["alloc_again_short"]))
    runs = modes(src, drv)
    for mode, assign in runs + runs[:1]:
        code += ["\t" + a for a in assign]
        for f in ("again", "again_short"):
            if not any("_attr.%s.max" % f in a for a in assign) or (f == "again_short" and not wdr):
                continue
            expo = ""
            if drv == "gc6603" and f == "again":
                tab = "gc6603_again_lut" + ("_hdr" if mode else "") + "_rows"
                expo = """
		struct tx_isp_subdev sd = { { { %d } } };
		unsigned int k, hit = 0;
		gc6603_set_expo(&sd, (int)((c << 16) | 0x20));
		for (k = 0; k < sizeof(%s) / sizeof(%s[0]); k++)
			if (%s[k].gain == r)
				hit = regs[0x914] == %s[k].reg0914 && regs[0x915] == %s[k].reg0915 &&
				      regs[0x225] == %s[k].reg0225 && regs[0xe67] == %s[k].reg0e67;
		if (!hit) { if (bad++ < 5) printf("mode %d gain %%u: registers are not the row of %%u\\n", g, r); }
""" % ((mode,) + (tab,) * 7 + (mode,))
            if drv == "sc630ai" and f == "again":
                expo = """
		unsigned int k, hit = 0;
		for (k = 0; k < sizeof(%s) / sizeof(%s[0]); k++)
			hit |= %s[k].gain == r && %s[k].value == c;
		if (!hit) { if (bad++ < 5) printf("mode %d gain %%u: code %%#x is not of the table of this mode\\n", g, c); }
""" % (("sc630ai_again" + ("_dag" if mode else "") + "_lut_rows",) * 4 + (mode,))
            code.append("""
	for (g = %(d)s_attr.%(f)s.min; g <= %(d)s_attr.%(f)s.max + 2000; g++) {
		c = 0xdead;
		r = %(d)s_attr.sensor_ctrl.alloc_%(f)s(g, 16, &c);
		if (c == 0xdead || r > g || !(%(n)s)) {
			if (bad++ < 5) printf("mode %(m)d %(f)s gain %%u: code %%#x, gain back %%u\\n", g, c, r);
			continue;
		}
%(e)s	}
	if (%(d)s_attr.%(f)s.value > %(d)s_attr.%(f)s.max) bad++;
""" % {"d": drv, "f": f, "m": mode, "e": expo, "n": entry})
    code.append('\tprintf("%d bad\\n", bad);\n\treturn bad != 0;\n}\n')
    return "\n".join(code)


def run(path, drv):
    with tempfile.TemporaryDirectory() as d:
        c = os.path.join(d, "t.c")
        open(c, "w").write(program(path, drv))
        subprocess.run(["gcc", "-w", "-O1", "-o", d + "/t", c], check=True)
        p = subprocess.run([d + "/t"], capture_output=True, text=True, timeout=120)
    err = "read past the table end (signal %d)" % -p.returncode if p.returncode < 0 else ""
    print("%s %s: %s" % ("ok  " if p.returncode == 0 else "FAIL", path,
                         (p.stdout.strip() + " " + err).strip()))
    return p.returncode == 0


ok = True
for k in ("3.10.14", "4.4.94"):
    ok &= run(k + "/sensor-src/t32/gc6603.c", "gc6603")
    ok &= run(k + "/sensor-src/t32/sc630ai.c", "sc630ai")
ok &= run("7.x/sensor-src/t32pro/gc5613.c", "gc5613")
sys.exit(0 if ok else 1)
