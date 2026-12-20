# Standalone plugin builds use the configured compiler and flags too.
root := $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/../..)
.PHONY: all plugins clean
all: plugins
plugins:
	+@$(MAKE) -C "$(root)" plugins
clean:
	+@$(MAKE) -C "$(root)" clean-plugins
