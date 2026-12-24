"""Для PlatformIO: команда «pio run -t esp32» собирает прошивку и прошивает её через ESP32 с wireless-esp8266-dap."""
import os
Import('env')  # noqa: F821

env.AddCustomTarget(  # noqa: F821
    'esp32', '$BUILD_DIR/${PROGNAME}.elf',
    '"$PYTHONEXE" "%s" --esp32 %s program "$BUILD_DIR/${PROGNAME}.elf"' % (
        os.path.join(env.subst('$PROJECT_DIR'), 'tools', 'scope.py'),  # noqa: F821
        env.GetProjectOption('custom_esp32', 'dap.local')),            # noqa: F821
    title='Upload via ESP32', description='Build and flash over Wi-Fi through an ESP32 probe')
