-- Tags: no-random-settings

-- It is not allowed to have experimental settings enabled by default.

-- However, some settings in the experimental tier are meant to control another experimental feature, and then they can be enabled as long as the feature itself is disabled.
-- These are in the exceptions list inside NOT IN.
<<<<<<< HEAD
-- Check `default`, not `value`: a CI configuration may enable an experimental setting in the profile.
SELECT name, default FROM system.settings WHERE tier = 'Experimental' AND type = 'Bool' AND default != '0' AND name NOT IN ('throw_on_unsupported_query_inside_transaction', 'time_series_prefer_recent_samples_table', 'gpu_aggregation_hash_table');
=======
SELECT name, value FROM system.settings WHERE tier = 'Experimental' AND type = 'Bool' AND value != '0' AND name NOT IN (
  'throw_on_unsupported_query_inside_transaction',
  'time_series_prefer_recent_samples_table',
  'allow_experimental_export_merge_tree_part',
-- turned ON for Altinity Antalya builds specifically
  'allow_experimental_iceberg_read_optimization'
);
>>>>>>> 40e33702cf4a (Merge pull request #2399 from Altinity/feature/antalya-26.8/auto-grp-pr-2141)
SELECT name, value FROM system.merge_tree_settings WHERE tier = 'Experimental' AND type = 'Bool' AND value != '0' AND name NOT IN ('remove_rolled_back_parts_immediately');
