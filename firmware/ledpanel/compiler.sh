#!/bin/sh
# Compile le firmware du panneau. Les options retirent le débogage de WiFiManager : sans elles,
# le binaire dépasse la partition OTA de 1,25 Mo. Le fichier à publier : build/ledpanel.ino.bin
cd "$(dirname "$0")"
CLI="${ARDUINO_CLI:-/Applications/Arduino IDE.app/Contents/Resources/app/lib/backend/resources/arduino-cli}"
"$CLI" compile --fqbn esp32:esp32:esp32:PartitionScheme=default,DebugLevel=none \
  --build-property "compiler.cpp.extra_flags=-DWM_NODEBUG -DWM_NOHELP -DWM_NOINFO" \
  --output-dir build . && ls -l build/ledpanel.ino.bin
