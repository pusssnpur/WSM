#!/bin/zsh
# Installs WSMProAudio.driver into /Library/Audio/Plug-Ins/HAL and reloads coreaudiod.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
cd "$HERE"
make
sudo rm -rf /Library/Audio/Plug-Ins/HAL/WSMProAudio.driver
sudo cp -R WSMProAudio.driver /Library/Audio/Plug-Ins/HAL/
sudo chown -R root:wheel /Library/Audio/Plug-Ins/HAL/WSMProAudio.driver
sudo launchctl kickstart -kp system/com.apple.audio.coreaudiod
echo "WSMProAudio.driver installed and coreaudiod restarted."
