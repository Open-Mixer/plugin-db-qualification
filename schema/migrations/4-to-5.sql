-- SPDX-License-Identifier: GPL-3.0-or-later
-- Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
-- The qualification store from user_version 4 to 5 (this repository's qualification store spec, sections 3.6 and 3.10):
-- 5 adds host_pin, host_pin_file and pin_accepted, plugin-hostd's own pins (plugin-hostd#429, owner ruling 2026-12-05).
-- No column of 4 is gone or renamed, no word moves, and nothing is measured again: the DDL creates the three tables
-- empty, and the pins of plugin-hostd's old files are imported into them by `plugin-qualification-db-write import-pins`
-- (section 3.10), the same rows from the same lines, never a new measurement.

-- the items 5's table host_pin reads (its word columns' rows, as the writer's checker writes them)
INSERT OR IGNORE INTO v1_word_check (tbl, col, domain, item) VALUES
  ('host_pin', 'pool', 'qualification', 'QUALIFICATION_STEP_RESULTS'),
  ('host_pin', 'verdict', 'qualification', 'QUALIFICATION_PIN_VERDICTS');
