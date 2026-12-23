VERSION := 0.1.0
BUILD := 45
MIN_DRIVERKIT := 24.0
MIN_MACOS := 15.0
ARCHS := arm64 x86_64

-include signing.mk
HOST_ID ?= $(DEXT_ID).HOST
IDENTITY ?= Apple Development
PROFILES := $(HOME)/Library/Developer/Xcode/UserData/Provisioning Profiles

OUT := build
DRIVER_ENTITLEMENTS := $(OUT)/driver.entitlements
HOST_ENTITLEMENTS := $(OUT)/host.entitlements
GEN := $(OUT)/gen
APP := $(OUT)/CH34X.app
DEXT := $(APP)/Contents/Library/SystemExtensions/$(DEXT_ID).dext

SDK := $(shell xcrun --sdk driverkit --show-sdk-path)
MACSDK := $(shell xcrun --sdk macosx --show-sdk-path)
IIG := $(shell xcrun -f iig)
CXX := $(shell xcrun -f clang++)
FRAMEWORKS := $(SDK)/System/DriverKit/System/Library/Frameworks

IIGS := $(wildcard driver/*.iig)
CLASSES := $(patsubst driver/%.iig,%,$(IIGS))
HEADERS := $(CLASSES:%=$(GEN)/%.h)
SOURCES := $(wildcard driver/*.cpp) $(CLASSES:%=$(GEN)/%.iig.cpp)
CXXFLAGS := -std=gnu++20 -O2 -g -Wall -Wextra -Werror -Wno-unused-parameter -fno-exceptions -fno-rtti -fvisibility-inlines-hidden -DDRIVER_BUILD=$(BUILD) -Iprotocol -Idriver -I$(GEN)

.SECONDARY:
.PHONY: bench all test install uninstall probe clean signing
all: signing $(APP)/Contents/_CodeSignature/CodeResources

signing:
	@test -n "$(DEXT_ID)" || { echo "Copy signing.mk.example to signing.mk and set DEXT_ID to your own driver identifier"; exit 1; }

$(GEN)/%.h $(GEN)/%.iig.cpp: driver/%.iig
	@mkdir -p $(GEN)
	$(IIG) --def $(abspath $<) --header $(GEN)/$*.h --impl $(GEN)/$*.iig.cpp --deployment-target $(MIN_DRIVERKIT) -- -isysroot $(SDK) -x c++ -std=gnu++20 -D__IIG=1 -F$(FRAMEWORKS)

$(OUT)/dext-%: $(SOURCES) $(HEADERS) $(wildcard driver/*.hpp protocol/*.hpp) Makefile
	$(CXX) -target $*-apple-driverkit$(MIN_DRIVERKIT) -isysroot $(SDK) -F$(FRAMEWORKS) $(CXXFLAGS) $(SOURCES) -framework DriverKit -framework USBDriverKit -framework SerialDriverKit -o $@

$(OUT)/host-%: host/main.swift Makefile
	@mkdir -p $(OUT)
	xcrun swiftc -O -target $*-apple-macosx$(MIN_MACOS) -sdk $(MACSDK) $< -o $@

$(APP)/Contents/_CodeSignature/CodeResources: $(ARCHS:%=$(OUT)/dext-%) $(ARCHS:%=$(OUT)/host-%) scripts/bundle.py $(wildcard driver/*.entitlements host/*.entitlements signing.mk)
	rm -rf $(APP)
	python3 scripts/bundle.py --app $(APP) --dext $(DEXT) --dext-id $(DEXT_ID) --host-id $(HOST_ID) --version $(VERSION) --build $(BUILD) --profiles "$(PROFILES)" --min-macos $(MIN_MACOS) --min-driverkit $(MIN_DRIVERKIT) --driver-entitlements $(DRIVER_ENTITLEMENTS) --host-entitlements $(HOST_ENTITLEMENTS)
	lipo -create $(ARCHS:%=$(OUT)/dext-%) -output $(DEXT)/$(DEXT_ID)
	lipo -create $(ARCHS:%=$(OUT)/host-%) -output $(APP)/Contents/MacOS/CH34X
	codesign --force --options runtime --timestamp=none --sign "$(IDENTITY)" --entitlements $(DRIVER_ENTITLEMENTS) $(DEXT)
	codesign --force --options runtime --timestamp=none --sign "$(IDENTITY)" --entitlements $(HOST_ENTITLEMENTS) $(APP)
	codesign --verify --strict --deep $(APP)

test: $(OUT)/wire_test
	$(OUT)/wire_test

$(OUT)/wire_test: tests/wire_test.cpp $(wildcard protocol/*.hpp)
	@mkdir -p $(OUT)
	$(CXX) -isysroot $(MACSDK) -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -Iprotocol $< -o $@

probe: $(OUT)/probe $(OUT)/txlab

bench: $(OUT)/bench
$(OUT)/bench: tools/bench.cpp
	@mkdir -p $(OUT)
	xcrun clang++ -isysroot $(MACSDK) -std=gnu++20 -O2 -Wall -Wextra -Werror $< -o $@

$(OUT)/probe $(OUT)/txlab: $(OUT)/%: tools/%.cpp $(wildcard protocol/*.hpp)
	@mkdir -p $(OUT)
	$(CXX) -isysroot $(MACSDK) -std=c++20 -O2 -Wall -Wextra -Iprotocol $< $$(pkg-config --cflags --libs libusb-1.0) -o $@

install: all
	rm -rf /Applications/CH34X.app
	ditto $(APP) /Applications/CH34X.app
	/Applications/CH34X.app/Contents/MacOS/CH34X activate
	/Applications/CH34X.app/Contents/MacOS/CH34X restart

uninstall:
	/Applications/CH34X.app/Contents/MacOS/CH34X deactivate

clean:
	rm -rf $(OUT)
