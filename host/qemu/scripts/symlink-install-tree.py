#!/usr/bin/env python3
# P0 local: symlink creation is blocked on this host (Developer Mode off).
# Make this postconf script a no-op so meson setup can complete; the build
# never uses qemu-bundle (we run the exe from build/).
import sys
sys.exit(0)
