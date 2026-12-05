-- SPDX-License-Identifier: GPL-3.0-or-later
-- Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
-- The qualification store from user_version 2 to 5 (this repository's qualification store spec, sections 3.6, 6.0, 3.8 and 3.10):
-- 3 adds the tables no_figures and no_figures_file, a quick check that ran and ended with no figures, which the DDL
-- creates empty, with the word_check rows of no_figures' word columns, which a layer of 2 does not hold, and 4 the scheme
-- of each file digest. No column of 2 is gone or renamed, and no word moves.

-- 3 to 4 (section 3.8): every file digest of 3 is file/1, the whole file's; the runner then rehashes a record whose
-- files are installed and are the ones it was measured on (elf-load/1 for an ELF file), and keeps every other file/1
UPDATE v1_record_file SET scheme = 'file/1';

INSERT OR IGNORE INTO v1_word_check (tbl, col, domain, item) VALUES
  ('no_figures', 'format', 'plugin-db', 'PLUGIN_DB_ADDRESS_FORMATS'),
  ('no_figures', 'host', 'qualification', 'QUALIFICATION_HOST_PROFILES'),
  ('no_figures', 'reason', 'qualification', 'QUALIFICATION_NO_FIGURES_REASONS');

-- 4 to 5 (section 3.10): memory_run_cell gains mem_limit_bytes and mem_limit_mechanism, NULL in every row of before (a
-- memoryRun cell of before held no memoryLimit), the word_check row of the new word column, and the param word columns' row
-- of the memory limit mechanisms (a reason's memoryLimitMechanism, plugin-hostd#423).
INSERT OR IGNORE INTO v1_word_check (tbl, col, domain, item) VALUES
  ('memory_run_cell', 'mem_limit_mechanism', 'qualification', 'QUALIFICATION_MEMORY_LIMIT_MECHANISMS'),
  ('reason_param', 'word', 'qualification', 'QUALIFICATION_MEMORY_LIMIT_MECHANISMS'),
  ('adapter_param', 'word', 'qualification', 'QUALIFICATION_MEMORY_LIMIT_MECHANISMS'),
  ('adapter_cell_param', 'word', 'qualification', 'QUALIFICATION_MEMORY_LIMIT_MECHANISMS');
