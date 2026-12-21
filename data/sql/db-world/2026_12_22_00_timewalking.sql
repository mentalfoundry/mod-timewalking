-- mod-timewalking
-- Show "Battling Through Time" (4368) as a debuff (red border, cannot be clicked off).
-- 0x1000 = SPELL_ATTR0_CU_NEGATIVE_EFF0
DELETE FROM `spell_custom_attr` WHERE `spell_id` = 4368;
INSERT INTO `spell_custom_attr` (`spell_id`, `attributes`) VALUES (4368, 0x1000);

DELETE FROM `command` WHERE `name` IN ('timewalk', 'timewalk on', 'timewalk off');
INSERT INTO `command` (`name`, `security`, `help`) VALUES
('timewalk', 0, 'Syntax: .timewalk\nShows whether timewalking is on and how you are scaled where you are.'),
('timewalk on', 0, 'Syntax: .timewalk on\nTurn timewalking on: fight at the level of old regions (Azeroth 60, Outland 70) when you are above it.'),
('timewalk off', 0, 'Syntax: .timewalk off\nTurn timewalking off: fight at your full level everywhere.');
