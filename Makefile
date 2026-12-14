# Сборка: make            -> liquid-glass.so
#         make clean
# Собирать тем же компилятором и под тот же Hyprland, что установлен (заголовки — пакет hyprland).

CXX      ?= g++
CXXFLAGS ?= -O2 -g
CXXFLAGS += -std=c++26 -fPIC -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers
PKGS      = hyprland pixman-1 libdrm hyprutils hyprlang aquamarine
CPPFLAGS += $(shell pkg-config --cflags $(PKGS))
LDLIBS   += -lGLESv2 -llua

SRC = src/main.cpp
OUT = liquid-glass.so

$(OUT): $(SRC) src/shaders.hpp src/glass_frag.hpp Makefile
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -shared $(SRC) -o $@ $(LDLIBS)

# Шейдер оболочки поменялся — перегенерировать src/glass_frag.hpp:
glass-frag:
	tools/gen-glass-frag.py > src/glass_frag.hpp.new && mv src/glass_frag.hpp.new src/glass_frag.hpp

clean:
	rm -f $(OUT)

.PHONY: clean glass-frag
