PROTOCOLS := $(shell pkg-config --variable=pkgdatadir wayland-protocols)
GENERATED := $(foreach p,xwayland-shell xdg-shell xdg-decoration xdg-output idle-inhibit linux-dmabuf fractional-scale viewporter wlr-layer-shell ext-data-control wlr-data-control text-input-v3 input-method-v2 virtual-keyboard-v1 presentation-time,native/generated/$(p).c native/generated/$(p).h)

.PHONY: build prepare check smoke smoke-switchblade
build: prepare switchblade
	blood build -o vampire

prepare: $(GENERATED)

native/generated/xwayland-shell.%: XML = $(PROTOCOLS)/staging/xwayland-shell/xwayland-shell-v1.xml
native/generated/xdg-shell.%: XML = $(PROTOCOLS)/stable/xdg-shell/xdg-shell.xml
native/generated/xdg-decoration.%: XML = $(PROTOCOLS)/unstable/xdg-decoration/xdg-decoration-unstable-v1.xml

native/generated/xdg-output.%: XML = $(PROTOCOLS)/unstable/xdg-output/xdg-output-unstable-v1.xml
native/generated/idle-inhibit.%: XML = $(PROTOCOLS)/unstable/idle-inhibit/idle-inhibit-unstable-v1.xml

native/generated/linux-dmabuf.%: XML = $(PROTOCOLS)/stable/linux-dmabuf/linux-dmabuf-v1.xml
native/generated/fractional-scale.%: XML = $(PROTOCOLS)/staging/fractional-scale/fractional-scale-v1.xml
native/generated/presentation-time.%: XML = $(PROTOCOLS)/stable/presentation-time/presentation-time.xml
native/generated/viewporter.%: XML = $(PROTOCOLS)/stable/viewporter/viewporter.xml
native/generated/wlr-layer-shell.%: XML = native/protocols/wlr-layer-shell-unstable-v1.xml

native/generated/ext-data-control.%: XML = native/protocols/ext-data-control-v1.xml
native/generated/wlr-data-control.%: XML = native/protocols/wlr-data-control-unstable-v1.xml
native/generated/text-input-v3.%: XML = $(PROTOCOLS)/unstable/text-input/text-input-unstable-v3.xml
native/generated/input-method-v2.%: XML = native/protocols/input-method-unstable-v2.xml
native/generated/virtual-keyboard-v1.%: XML = native/protocols/virtual-keyboard-unstable-v1.xml

native/generated/%.c:
	mkdir -p $(@D)
	wayland-scanner private-code $(XML) $@

native/generated/%.h:
	mkdir -p $(@D)
	wayland-scanner server-header $(XML) $@

check: prepare
	blood check
	blood test
	blood lint

SMOKE := session input popup present layer bus greeter sound shot notify settings settings_displays appearance xwayland dnd xdnd displays scale ime
export VAMPIRE_CHECK_FRAMES := 1
.PHONY: $(SMOKE:%=smoke-%)
smoke: build
	$(MAKE) --no-print-directory -j$(words $(SMOKE)) --output-sync $(SMOKE:%=smoke-%)

# Xvfb needs software Vulkan (vulkan-swrast on Arch) to run the real launcher.
smoke-switchblade: build
	VAMPIRE_TEST_SWITCHBLADE=1 bash tests/input.sh

# The bus and sound probes build standalone packages outside this checkout.
smoke-bus smoke-sound: export BLOOD_TOOLCHAIN ?= $(shell sed -n 's/^ *toolchain: "\([^"]*\)".*/\1/p' package.blood)

$(SMOKE:%=smoke-%): smoke-%:
	$(if $(wildcard tests/$*.sh),bash tests/$*.sh,python3 tests/$*.py ./vampire)

# The launcher, in the version its package pins.
SWITCHBLADE_VERSION := $(shell sed -n 's/^pkgver=//p' packaging/switchblade/PKGBUILD)
SWITCHBLADE_SHA256 := $(shell sed -n "s/^sha256sums=.'\([0-9a-f]*\)'.*/\1/p" packaging/switchblade/PKGBUILD)
SWITCHBLADE_URL := https://github.com/anomalyco/switchblade/releases/download/v$(SWITCHBLADE_VERSION)/switchblade-$(SWITCHBLADE_VERSION)-linux-x64

.PHONY: switchblade
switchblade:
	@set -eu; \
	if test -x $@ && echo '$(SWITCHBLADE_SHA256)  $@' | sha256sum --check --status; then exit 0; fi; \
	tmp=$$(mktemp ./$@.XXXXXX); trap 'rm -f "$$tmp"' EXIT; \
	curl -fLsS --retry 3 '$(SWITCHBLADE_URL)' -o "$$tmp"; \
	echo "$(SWITCHBLADE_SHA256)  $$tmp" | sha256sum --check; \
	chmod 755 "$$tmp"; mv -f "$$tmp" $@
