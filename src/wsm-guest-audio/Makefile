# Builds WSMProAudio.driver (macOS CoreAudio AudioServerPlugIn) inside the macOS guest.
BUNDLE := WSMProAudio.driver
BIN    := $(BUNDLE)/Contents/MacOS/WSMProAudio
CXX    := clang++
CXXFLAGS := -std=c++20 -O2 -Wall -Wextra -I../wsm-proto/include -bundle
LDFLAGS  := -framework CoreAudio -framework CoreFoundation

all: $(BIN)

$(BIN): wsm_pro_audio_plugin.cpp ../wsm-proto/include/wsm/pro_audio_shm.hpp Info.plist
	mkdir -p $(BUNDLE)/Contents/MacOS
	cp Info.plist $(BUNDLE)/Contents/Info.plist
	$(CXX) $(CXXFLAGS) wsm_pro_audio_plugin.cpp -o $(BIN) $(LDFLAGS)

clean:
	rm -rf $(BUNDLE)

.PHONY: all clean
