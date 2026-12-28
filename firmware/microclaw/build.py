"""Build from the generated FSP 2.2.1 MicroClaw project, in a separate directory."""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import secrets
import shutil
import subprocess
import sys

base = Path("D:/ra6w1/microclaw-net")
source = base / "ra6w1_microclaw_net"
loopback = "--pwm-loopback" in sys.argv
vtest = "--vtest" in sys.argv or "--buckboost" in sys.argv
voice = "--voice" in sys.argv
if voice and (loopback or "--power-pins" in sys.argv):
    sys.exit("--voice cannot share an image with bare-board pulse tests.")
power_pins = "--power-pins" in sys.argv or vtest or voice
if power_pins and loopback:
    sys.exit("Choose either --power-pins or --pwm-loopback. Their wiring differs.")
if vtest:
    project = base / ("bb_voice" if voice else "power_bb")
elif power_pins:
    project = base / ("voice" if voice else "power_pins")
else:
    project = base / ("pwm_loopback" if loopback else "phone_setup")
debug = project / "Debug"
arm = Path("E:/toolchain/ARM/13.3 rel1/bin")
here = Path(__file__).resolve().parent
key = base / "secrets/setup_key.h"
if not key.exists():
    key.write_text('#define MC_SETUP_KEY "' + secrets.token_hex(10) + '"\n', encoding="ascii")

for folder in ["src", "ra", "rafw_cfg", "rafw_gen", "script", "scripts", "test_files"]:
    shutil.copytree(source / folder, project / folder, dirs_exist_ok=True)
shutil.copy2(source / "configuration.xml", project)
for f in here.glob("*.c"):
    if not f.name.startswith("test_"):
        shutil.copy2(f, project / "src")
shutil.copy2(here / "portal.h", project / "src")
shutil.copy2(here / "mc_core.h", project / "src")
for header in ("mc_supply.h","mc_supply_words.h"):
    shutil.copy2(here / header, project / "src")
for header in (["pwm_loopback.h"] if loopback else ["mc_oled.h", "mc_oled_labels.h", "mc_mic.h"]):
    shutil.copy2(here / header, project / "src")
if voice:
    for header in ("voice_kws.h", "voice_pattern.h", "voice_weights.h", "mc_voice.h", "voice_font.h",
                   "voice_audio.h", "voice_store.h", "mc_asr.h"):
        shutil.copy2(here / header, project / "src")
    vectors = project / "rafw_gen/vector_data.c"
    text = vectors.read_text()
    irq = "            [15] = TDES_CBC_Handler,"
    table = text.split("g_vector_table[BSP_IRQ_VECTOR_MAX_ENTRIES]")[-1]
    if table.count(irq) != 1 or "[10] =" in table:
        sys.exit("Check the FSP DAI_RX vector allocation before building")
    vectors.write_text("extern void voice_rx_isr(void);\n" + text.replace(
        irq, "            [10] = voice_rx_isr,\n" + irq))
if power_pins and (not voice or vtest):
    for header in ("mc_bridge.h", "bridge_timing.h"):
        shutil.copy2(here / header, project / "src")
    shutil.copy2(here.parent / "core/fs_gate_test.h", project / "src")
if vtest:
    for header in ("mc_vtest.h", "bb_control.h", "vtest_control.h"):
        shutil.copy2(here / header, project / "src")
    shutil.copy2(here.parent / "core/fs_gate_test.c", project / "src")
    # This FSP build uses the flash vector table, not a writable VTOR copy.
    vectors = project / "rafw_gen/vector_data.c"
    text = vectors.read_text()
    irq = "            [30] = RTC_IF_EXTWK_Handler,"
    if text.count(irq) != 1 or "[29] =" in text:
        sys.exit("Check the FSP AUX_ADC vector allocation before building")
    vectors.write_text("extern void vtest_adc_isr(void);\n" + text.replace(
        irq, "            [29] = vtest_adc_isr,\n" + irq))
shutil.copy2(here / "example_root.h", project / "src")
tls_config = project / "rafw_cfg/arm/mbedtls/config.h"
data = tls_config.read_bytes()
option = data.index(b"#define MBEDTLS_SHA384_C")
switch = data.rindex(b"#if 0", 0, option)
assert not data[switch + 5:option].strip()
tls_config.write_bytes(data[:switch] + b"#if 1" + data[switch + 5:])
for name in ("mc_energy.h", "ann.h", "ann_data.h", "mc_bench.h", "mc_stream.h", "mc_assistant.h", "deepseek.h", "deepseek_root.h", "feishu_event.h", "feishu_tools.h", "feishu_board.h"):
    shutil.copy2(here / name, project / "src")
for name in ("fs_control.c", "fs_control.h"):
    shutil.copy2(here.parent / "core" / name, project / "src")
json_dir = Path("D:/ra6w1/src/ek_ra6w1-exampleprojects/example_projects/ek_ra6w1/wifi_open_weather_map_ek_ra6w1_ep/e2studio/src/3rd_party")
for name in ("cJSON.c", "cJSON.h"):
    shutil.copy2(json_dir / name, project / "src")
schema = project / "ra/fsp/src/bsp_w/mcu/ra6w1/ra6w1_platform_nvparam.h"
data = schema.read_bytes()
end = data.index(b"NVPARAM_AREA_END()", data.index(b"NVPARAM_AREA(appcfg,"))
params = b'NVPARAM_VARPARAM("MC_HOME", 100)\nNVPARAM_VARPARAM("MC_TRY", 100)\nNVPARAM_VARPARAM("MC_BOT", 180)\n'
if voice:
    # The SDK's VEE string staging buffer is only 1024 bytes. Preserve all existing IDs.
    for i in range(4):
        params += f'NVPARAM_VARPARAM("MC_WK1_{i}", 792)\n'.encode()
schema.write_bytes(data[:end] + params + data[end:])

debug.mkdir(exist_ok=True)
for f in (source / "Debug").glob("*"):
    if f.suffix in (".ld", ".h"):
        shutil.copy2(f, debug)
if vtest:
    # Keep the PI and fault handlers on the same RAM path as the ADC ISR.
    ld = debug / "fsp_gen.ld"
    text = ld.read_text()
    if text.count("*(.text*)") != 1 or text.count("*(.ram_code_from_flash)") != 1:
        sys.exit("Review the FSP code placement for vtest")
    text = text.replace("*(.text*)", "*(EXCLUDE_FILE (*fs_gate_test.o *fs_control.o) .text*)")
    ld.write_text(text.replace("*(.ram_code_from_flash)", "*(.ram_code_from_flash)\n  *fs_gate_test.o(.text*)\n  *fs_control.o(.text*)"))

def compile_unit(f):
    target = debug / f.relative_to(source / "Debug")
    target.parent.mkdir(exist_ok=True, parents=True)
    args = f.read_text().replace(source.name, project.name)
    args = "-DINCLUDE_uxTaskGetStackHighWaterMark=1 " + args
    if voice:
        # Concurrent voice, Feishu, MQTT and telemetry connections. Leave RX at 16 KiB.
        args = "-DMBEDTLS_SSL_OUT_CONTENT_LEN=2048 " + args
    if power_pins and f.name in ("app_task_entry.o.in", "mc_net_console.o.in", "mc_wifi_probe.o.in"):
        args = "-DMC_POWER_PINS " + args
        if vtest:
            args = "-DMC_VTEST " + args
        if voice:
            args = "-DMC_VOICE " + args
    if loopback and f.name == "mc_net_console.o.in":
        args = "-DMC_PWM_LOOPBACK " + args
    if f.name == "mc_wifi_probe.o.in":
        args = '-I"../../secrets" ' + args
        if "--initial" in sys.argv:
            args = "-DMC_USE_INITIAL_WIFI " + args
    target.write_text(args)
    subprocess.run([arm / "arm-none-eabi-gcc.exe", "@" + str(target)], cwd=debug, check=True)

units = list((source / "Debug").rglob("*.o.in"))
units.sort(key=lambda f: f.parent.name != "src")
with ThreadPoolExecutor(8) as pool:
    list(pool.map(compile_unit, units))
controls = ["fs_control", "fs_gate_test"] if vtest else ["fs_control"]
for unit in controls:
    control_args = (debug / "src/mc_net_console.o.in").read_text().replace("mc_net_console", unit)
    (debug / f"src/{unit}.o.in").write_text(control_args)
    subprocess.run([arm / "arm-none-eabi-gcc.exe", f"@src/{unit}.o.in"], cwd=debug, check=True)
json_args = (debug / "src/mc_wifi_probe.o.in").read_text().replace("mc_wifi_probe", "cJSON")
(debug / "src/cJSON.o.in").write_text(json_args)
subprocess.run([arm / "arm-none-eabi-gcc.exe", "@src/cJSON.o.in"], cwd=debug, check=True)
link = (source / "Debug" / (source.name + ".elf.in")).read_text().replace(source.name, project.name)
objects = " ".join(f"./src/{unit}.o" for unit in controls)
(debug / "link.in").write_text(link.replace("./src/mc_wifi_probe.o", f"./src/mc_wifi_probe.o {objects} ./src/cJSON.o"))
subprocess.run([arm / "arm-none-eabi-gcc.exe", "@link.in"], cwd=debug, check=True)
name = project.name
subprocess.run([arm / "arm-none-eabi-size.exe", name+".elf"], cwd=debug, check=True)
subprocess.run([arm / "arm-none-eabi-objcopy.exe", "-Obinary", name+".elf", name+".bin"], cwd=debug, check=True)
subprocess.run([sys.executable, "../scripts/gen_rrq61_flash_image.py", name+".bin", name+".img"], cwd=debug, check=True)
shutil.copyfile(debug / (name+".img"), debug / (name+".img.bin"))
