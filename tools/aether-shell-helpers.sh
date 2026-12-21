#!/usr/bin/env bash
# Minimal interactive-shell entry points for this checkout.
unalias aqemu aether-test 2>/dev/null || true

aqemu() {
    "$HOME/Projects/aether/tools/aqemu.sh" "$@"
}

aether_test() {
    "$HOME/Projects/aether/tools/aether-test.sh" "$@"
}

alias aether-test='aether_test'
