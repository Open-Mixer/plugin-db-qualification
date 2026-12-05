-- SPDX-License-Identifier: GPL-3.0-or-later
-- Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
-- The qualification store from user_version 4 to 5 (this repository's qualification store spec, sections 3.6 and 3.10):
-- 5 adds memory_run_cell.mem_limit_bytes and .mem_limit_mechanism, the memory bound a memory-only cell ended at
-- (memoryRun.cells[].memoryLimit), as cell holds it for a grid cell. No column of 4 is gone or renamed, and no word moves.

-- 4 to 5 (section 3.10): the two columns are NULL in every row of 4 (a memoryRun cell of 4 held no memoryLimit), and the
-- word_check row of the new word column, and the param word columns' row of the memory limit mechanisms (a reason's
-- memoryLimitMechanism, plugin-hostd#423).
INSERT OR IGNORE INTO v1_word_check (tbl, col, domain, item) VALUES
  ('memory_run_cell', 'mem_limit_mechanism', 'qualification', 'QUALIFICATION_MEMORY_LIMIT_MECHANISMS'),
  ('reason_param', 'word', 'qualification', 'QUALIFICATION_MEMORY_LIMIT_MECHANISMS'),
  ('adapter_param', 'word', 'qualification', 'QUALIFICATION_MEMORY_LIMIT_MECHANISMS'),
  ('adapter_cell_param', 'word', 'qualification', 'QUALIFICATION_MEMORY_LIMIT_MECHANISMS');
