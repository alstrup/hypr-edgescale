CXXFLAGS ?= -O2 -g
# Built to a temp file and renamed: overwriting a .so that Hyprland has loaded would crash it.
edgescale.so: main.cpp labels.hpp
	g++ -shared -fPIC -std=c++26 -fno-access-control -fno-gnu-unique -DEDGESCALE_LABELS='"$(CURDIR)/labels.conf"' $(CXXFLAGS) $< -o $@.tmp $$(pkg-config --cflags hyprland)
	mv $@.tmp $@
clean:
	rm -f edgescale.so
