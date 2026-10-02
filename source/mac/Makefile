BINARY          = snapcast_source_watch_channel.out
C_SRCS          = main.c logging.c config.c coreaudio.c dialog.c stream.c watchdog.c process_utils.c
H_SRCS          = logging.h config.h coreaudio.h dialog.h stream.h watchdog.h process_utils.h
PLIST_SRC       = com.snapcast_source.watch_channel.plist
PLIST_DEST      = $(HOME)/Library/LaunchAgents/com.snapcast_source.watch_channel.plist
CHANNEL_NAME_FILE    = $(PWD)/snapcast_source_channel_name
CFLAGS               = -O2 -Wall -DSNAPCAST_SOURCE_CHANNEL_NAME_FILE=\"$(CHANNEL_NAME_FILE)\"
FRAMEWORKS      = -framework CoreAudio -framework CoreFoundation
LABEL           = com.snapcast_source.watch_channel

APP_NAME        = SnapcastSourceWatcher
APP_BUNDLE      = $(APP_NAME).app
APP_BUNDLE_ID   = com.snapcast_source.watch_channel.app
APP_INFO_PLIST  = Info.plist
APP_EXECUTABLE  = $(APP_BUNDLE)/Contents/MacOS/$(APP_NAME)
LSREGISTER      = /System/Library/Frameworks/CoreServices.framework/Versions/A/Frameworks/LaunchServices.framework/Versions/A/Support/lsregister

.PHONY: all build bundle install uninstall stop

all: build

build: $(BINARY)

$(BINARY): $(C_SRCS) $(H_SRCS)
	$(CC) $(CFLAGS) $(C_SRCS) -o $@ $(FRAMEWORKS)

# Assemble the .app bundle from the already-compiled binary, ad-hoc sign it,
# and (re-)register it with LaunchServices. Re-run on every `make bundle` so
# a stale cached signature/Info.plist is never silently reused.
bundle: $(BINARY) $(APP_INFO_PLIST)
	@echo "Assembling $(APP_BUNDLE)..."
	rm -rf $(APP_BUNDLE)
	mkdir -p $(APP_BUNDLE)/Contents/MacOS
	mkdir -p $(APP_BUNDLE)/Contents/Resources
	cp $(BINARY) $(APP_EXECUTABLE)
	chmod +x $(APP_EXECUTABLE)
	cp $(APP_INFO_PLIST) $(APP_BUNDLE)/Contents/Info.plist
	codesign --force --deep --sign - --identifier $(APP_BUNDLE_ID) $(APP_BUNDLE)
	@echo "--- codesign -dv (expect Info.plist=... bound, not 'not bound') ---"
	codesign -dv $(APP_BUNDLE)
	$(LSREGISTER) -f $(PWD)/$(APP_BUNDLE)
	@echo "$(APP_BUNDLE) assembled, signed, and registered."

# Stop any preexisting installation: the loaded launchd job (KeepAlive would
# otherwise respawn it), the `open` wrapper process, and any stray watcher
# processes under either the raw binary or the bundled executable name.
# The escaped dot keeps the pattern from matching the recipe's own shell.
stop:
	-@[ -f $(PLIST_DEST) ] && launchctl unload $(PLIST_DEST) 2>/dev/null || true
	-@launchctl remove $(LABEL) 2>/dev/null || true
	-@pkill -f '$(subst .,\.,$(BINARY))' 2>/dev/null || true
	-@pkill -f 'Contents/MacOS/$(APP_NAME)' 2>/dev/null || true
	-@pkill -f 'open .*$(subst .,\.,$(APP_BUNDLE))' 2>/dev/null || true

install: bundle $(PLIST_SRC) stop
	@sed "s|{{APP_BUNDLE_PATH}}|$(PWD)/$(APP_BUNDLE)|g" $(PLIST_SRC) > $(PLIST_DEST)
	launchctl load $(PLIST_DEST)
	@echo "Service installed and started via $(APP_BUNDLE)."

uninstall: stop
	rm -f $(PLIST_DEST)
	@echo "Service removed."
