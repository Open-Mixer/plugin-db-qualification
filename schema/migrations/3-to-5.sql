-- SPDX-License-Identifier: GPL-3.0-or-later
-- Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
-- The qualification store from user_version 3 to 5 (this repository's qualification store spec, sections 3.6 and 3.8):
-- 4 adds record_file.scheme and no_figures_file.scheme, the scheme each stored digest was taken in. No column of 3 is
-- gone or renamed, and no word moves.

-- 3 to 4 (section 3.8): every file digest of 3 is file/1, the whole file's; the runner then rehashes a record whose
-- files are installed and are the ones it was measured on (elf-load/1 for an ELF file), and keeps every other file/1
UPDATE v1_record_file SET scheme = 'file/1';
UPDATE v1_no_figures_file SET scheme = 'file/1';
-- 5 adds host_pin, host_pin_file and pin_accepted (plugin-hostd's own pins), which the DDL creates empty: 4-to-5.sql.

-- the items 5's table host_pin reads (its word columns' rows, as the writer's checker writes them), in a layer whose
-- words were checked against the qualification domain (a layer that lists no domain checks no word, and keeps so)
INSERT OR IGNORE INTO v1_word_check (tbl, col, domain, item)
  SELECT 'host_pin', 'pool', 'qualification', 'QUALIFICATION_STEP_RESULTS'
  WHERE EXISTS (SELECT 1 FROM v1_store_domain WHERE domain = 'qualification');
INSERT OR IGNORE INTO v1_word_check (tbl, col, domain, item)
  SELECT 'host_pin', 'verdict', 'qualification', 'QUALIFICATION_PIN_VERDICTS'
  WHERE EXISTS (SELECT 1 FROM v1_store_domain WHERE domain = 'qualification');
