# SPDX-License-Identifier: MIT
if(CONFIG_CRORB_KEYMAP AND CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
  target_sources(app PRIVATE aml_gate.c mod_pass.c mb_pass.c pair_bs.c scroll_coast.c motion_settle.c backlog_drop.c)
  target_sources_ifdef(CONFIG_CRORB_AUTO_OS app PRIVATE auto_os.c)
endif()
