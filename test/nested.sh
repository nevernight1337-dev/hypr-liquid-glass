#!/usr/bin/env bash
# Проба плагина во вложенном Hyprland: откроется окно с отдельным Hyprland внутри
# текущей сессии. Закрыть: Super+M внутри окна или просто закрыть окно.
# Параметры можно менять на лету из обычного терминала:
#   hyprctl --instance 1 eval 'hl.config({ plugin = { liquid_glass = { refraction = 60 } } })'
# (номер экземпляра — в `hyprctl instances`; 0 — ваша основная сессия, её не трогать).
set -euo pipefail
here="$(cd "$(dirname "$0")/.." && pwd)"
# LIQUID_GLASS_SO задан — пробуем эту сборку, liquid-glass.so в репозитории не пересобираем.
if [ -z "${LIQUID_GLASS_SO:-}" ]; then
    make -C "$here" >/dev/null
    export LIQUID_GLASS_SO="$here/liquid-glass.so"
fi
unset HYPRLAND_INSTANCE_SIGNATURE
exec Hyprland -c "$here/test/nested.lua"
