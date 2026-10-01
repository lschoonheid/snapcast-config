BINARY          = snapcast_source_watch_channel.out
C_SRC           = snapcast_source_watch_channel.c
INFO_PLIST      = Info.plist
BUNDLE_ID       = com.snapcast_source.watch_channel
PLIST_SRC       = com.snapcast_source.watch_channel.plist
PLIST_DEST      = $(HOME)/Library/LaunchAgents/com.snapcast_source.watch_channel.plist
CHANNEL_NAME_FILE    = $(PWD)/snapcast_source_channel_name
CFLAGS               = -O2 -Wall -DSNAPCAST_SOURCE_CHANNEL_NAME_FILE=\"$(CHANNEL_NAME_FILE)\"
LDFLAGS         = -Wl,-sectcreate,__TEXT,__info_plist,$(INFO_PLIST)
FRAMEWORKS      = -framework CoreAudio -framework CoreFoundation
LABEL           = com.snapcast_source.watch_channel

.PHONY: all build install uninstall stop

all: build

build: $(BINARY)

# Embedding Info.plist (via -sectcreate) and ad-hoc codesigning gives the
# binary a stable identity, so macOS can grant it Local Network permission
# instead of silently blocking its outbound LAN connections when a VPN with
# Local Network Privacy restrictions is active.
$(BINARY): $(C_SRC) $(INFO_PLIST)
	$(CC) $(CFLAGS) $(LDFLAGS) $< -o $@ $(FRAMEWORKS)
	codesign --force --sign - --identifier $(BUNDLE_ID) $@

# Stop any preexisting installation: the loaded launchd job (KeepAlive would
# otherwise respawn it) and any stray watcher processes, e.g. from another checkout.
# The escaped dot keeps the pattern from matching the recipe's own shell.
stop:
	-@[ -f $(PLIST_DEST) ] && launchctl unload $(PLIST_DEST) 2>/dev/null || true
	-@launchctl remove $(LABEL) 2>/dev/null || true
	-@pkill -f '$(subst .,\.,$(BINARY))' 2>/dev/null || true

install: build $(PLIST_SRC) stop
	@sed "s|{{BINARY_PATH}}|$(PWD)/$(BINARY)|g" $(PLIST_SRC) > $(PLIST_DEST)
	launchctl load $(PLIST_DEST)
	@echo "Service installed and started."

uninstall: stop
	rm -f $(PLIST_DEST)
	@echo "Service removed."
