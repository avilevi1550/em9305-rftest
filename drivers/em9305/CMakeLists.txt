# Copyright (c) 2026 Avi Levi
# SPDX-License-Identifier: Apache-2.0

zephyr_library()
zephyr_library_sources(em9305.c)
zephyr_library_sources_ifdef(CONFIG_EM9305_SHELL em9305_shell.c)
zephyr_library_sources_ifdef(CONFIG_EM9305_EMUL em9305_emul.c)
