-- SPDX-License-Identifier: GPL-3.0-or-later
-- Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
-- The qualification store from user_version 2 to 4 (this repository's qualification store spec, sections 3.6, 6.0 and 3.8):
-- 3 adds the tables no_figures and no_figures_file, a quick check that ran and ended with no figures, which the DDL
-- creates empty, and 4 the scheme of each file digest. No column of 2 is gone or renamed, and no word moves.

-- 3 to 4 (section 3.8): every file digest of 3 is file/1, the whole file's; the runner then rehashes a record whose
-- files are installed and are the ones it was measured on (elf-load/1 for an ELF file), and keeps every other file/1
UPDATE v1_record_file SET scheme = 'file/1';
