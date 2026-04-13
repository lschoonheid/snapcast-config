BINARY          = snapcast_source_watch_channel.out
C_SRC           = snapcast_source_watch_channel.c
PLIST_SRC       = com.snapcast_source.watch_channel.plist
PLIST_DEST      = $(HOME)/Library/LaunchAgents/com.snapcast_source.watch_channel.plist
CHANNEL_NAME_FILE    = $(PWD)/snapcast_source_channel_name
CFLAGS               = -O2 -Wall -DSNAPCAST_SOURCE_CHANNEL_NAME_FILE=\"$(CHANNEL_NAME_FILE)\"
FRAMEWORKS      = -framework CoreAudio -framework CoreFoundation

.PHONY: all build install uninstall

all: build

build: $(BINARY)

$(BINARY): $(C_SRC)
	$(CC) $(CFLAGS) $< -o $@ $(FRAMEWORKS)

install: build $(PLIST_SRC)
	@sed "s|{{BINARY_PATH}}|$(PWD)/$(BINARY)|g" $(PLIST_SRC) > $(PLIST_DEST)
	launchctl load $(PLIST_DEST)
	@echo "Service installed and started."

uninstall:
	-launchctl unload $(PLIST_DEST)
	rm -f $(PLIST_DEST)
	@echo "Service removed."
