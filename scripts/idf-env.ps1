# idf-env.ps1 - load the ESP-IDF v6.0.2 toolchain environment for this project.
# Usage (PowerShell):
#   . .\scripts\idf-env.ps1
#   idf.py build flash monitor
#
# Equivalent to the Espressif IDE activation profile, without activating the
# Python venv prompt or printing setup banners.

$env:IDF_PATH = "C:\esp\v6.0.2\esp-idf"
$env:IDF_TOOLS_PATH = "C:\Espressif\tools"
$env:IDF_PYTHON_ENV_PATH = "C:\Espressif\tools\python\v6.0.2\venv"
$env:IDF_COMPONENT_LOCAL_STORAGE_URL = "file://C:\Espressif\tools"
$env:ESP_IDF_VERSION = "6.0"
$env:IDF_VERSION = "6.0.2"
$env:IDF_CCACHE_ENABLE = "1"
$env:ESP_ROM_ELF_DIR = "C:\Espressif\tools\esp-rom-elfs\20241011/"
$env:OPENOCD_SCRIPTS = "C:\Espressif\tools\openocd-esp32\v0.12.0-esp32-20260424\openocd-esp32\share\openocd\scripts"

# Remove MSYS/MINGW markers so idf.py does not warn (Git for Windows in PATH)
Remove-Item Env:MSYSTEM -ErrorAction SilentlyContinue

$idfPath = @(
    "C:\Espressif\tools\ccache\4.12.1\ccache-4.12.1-windows-x86_64",
    "C:\Espressif\tools\cmake\4.0.3\bin",
    "C:\Espressif\tools\dfu-util\0.11\dfu-util-0.11-win64",
    "C:\Espressif\tools\esp-clang\esp-20.1.1_20250829\esp-clang\bin",
    "C:\Espressif\tools\esp-rom-elfs\20241011\",
    "C:\Espressif\tools\esp32ulp-elf\2.38_20240113\esp32ulp-elf\bin",
    "C:\Espressif\tools\esp32ulp-elf\2.38_20240113\esp32ulp-elf\esp32ulp-elf\bin",
    "C:\Espressif\tools\idf-exe\1.0.3\",
    "C:\Espressif\tools\ninja\1.12.1\",
    "C:\Espressif\tools\openocd-esp32\v0.12.0-esp32-20260424\openocd-esp32\bin",
    "C:\Espressif\tools\riscv32-esp-elf-gdb\17.1_20260402\riscv32-esp-elf-gdb\bin",
    "C:\Espressif\tools\riscv32-esp-elf\esp-15.2.0_20251204\riscv32-esp-elf\bin",
    "C:\Espressif\tools\riscv32-esp-elf\esp-15.2.0_20251204\riscv32-esp-elf\riscv32-esp-elf\bin",
    "C:\Espressif\tools\xtensa-esp-elf-gdb\17.1_20260402\xtensa-esp-elf-gdb\bin",
    "C:\Espressif\tools\xtensa-esp-elf\esp-15.2.0_20251204\xtensa-esp-elf\bin",
    "C:\Espressif\tools\xtensa-esp-elf\esp-15.2.0_20251204\xtensa-esp-elf\xtensa-esp-elf\bin",
    "C:\Espressif\tools\python\v6.0.2\venv\Scripts"
) -join ";"

$env:PATH = "$idfPath;$env:PATH"

function global:idf.py {
    & "C:\Espressif\tools\python\v6.0.2\venv\Scripts\python.exe" "C:\esp\v6.0.2\esp-idf\tools\idf.py" @args
}
