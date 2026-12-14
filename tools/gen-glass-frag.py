#!/usr/bin/env python3
"""Переводит glass.frag оболочки (Qt ShaderEffect, GLSL 440) в GLSL ES 3.0 для плагина.

Формулы не трогаются: меняются только объявления.
  • uniform-блок Qt -> отдельные uniform с теми же именами (qt_Matrix выброшен);
  • layout(binding=…) у текстур убран, блоки ставит плагин;
  • qt_TexCoord0 считается из gl_FragCoord: uOrigin — левый верхний угол стекла в px кадра,
    в кадре Hyprland y растёт вниз, как и у qt_TexCoord0.

Запуск: tools/gen-glass-frag.py [путь к glass.frag] > src/glass_frag.hpp
"""
import os
import re
import sys

src_path = sys.argv[1] if len(sys.argv) > 1 else os.path.expanduser("~/.config/quickshell/glass/shaders/glass.frag")
src = open(src_path, encoding="utf-8").read()

m = re.search(r"layout\(std140, binding = 0\) uniform buf \{(.*?)\n\};", src, re.S)
if not m:
    sys.exit("нет uniform-блока buf")
decls = []
for stmt in m.group(1).split(";"):
    stmt = " ".join(stmt.split())
    if not stmt or stmt.startswith("mat4 qt_Matrix"):
        continue
    decls.append("uniform " + stmt + ";")
src = src[: m.start()] + "\n".join(decls) + "\nuniform vec2 uOrigin;" + src[m.end():]

src = src.replace("#version 440", "#version 300 es\nprecision highp float;\nprecision highp int;", 1)
src = re.sub(r"layout\(location = 0\) in vec2 qt_TexCoord0;",
             "#define qt_TexCoord0 ((gl_FragCoord.xy - uOrigin) / uSize)", src)
src = re.sub(r"layout\(location = 0\) out vec4 fragColor;", "out vec4 fragColor;", src)
src = re.sub(r"layout\(binding = \d+\) uniform sampler2D", "uniform sampler2D", src)
if "layout(" in src:
    sys.exit("остался layout(…)")
if ")#\"" in src:
    sys.exit("в шейдере есть )#\"")

print("#pragma once")
print("// Сгенерировано tools/gen-glass-frag.py из ~/.config/quickshell/glass/shaders/glass.frag. Руками не править.")
print("// Шейдер — перенос FRAGMENT из engine.ts проекта liquid-glass:")
print("//   MIT © 2026 Bilal Abdullah Gürşen — https://github.com/bilalgursen/liquid-glass (LICENSE-liquid-glass)")
print("namespace LiquidGlass::Shaders {")
print('    inline constexpr const char* EXACT_FRAGMENT = R"#(' + src + ')#";')
print("}")
