-- SPDX-License-Identifier: GPL-3.0-or-later
-- Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
-- The qualification store from user_version 2 to 5 (this repository's qualification store spec, sections 3.6, 6.0 and 3.8):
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
-- 5 adds host_pin, host_pin_file and pin_accepted (plugin-hostd's own pins), which the DDL creates empty: 4-to-5.sql.

-- the items 5's table host_pin reads (its word columns' rows, as the writer's checker writes them), in a layer whose
-- words were checked against the qualification domain (a layer that lists no domain checks no word, and keeps so)
INSERT OR IGNORE INTO v1_word_check (tbl, col, domain, item)
  SELECT 'host_pin', 'pool', 'qualification', 'QUALIFICATION_STEP_RESULTS'
  WHERE EXISTS (SELECT 1 FROM v1_store_domain WHERE domain = 'qualification');
INSERT OR IGNORE INTO v1_word_check (tbl, col, domain, item)
  SELECT 'host_pin', 'verdict', 'qualification', 'QUALIFICATION_PIN_VERDICTS'
  WHERE EXISTS (SELECT 1 FROM v1_store_domain WHERE domain = 'qualification');
