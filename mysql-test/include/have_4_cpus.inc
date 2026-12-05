if (`select count(*) = 0 from information_schema.plugins where plugin_name = 'feedback' and plugin_status = 'active'`)
{
  --skip Needs the feedback plugin
}
if (`select variable_value < 4 from information_schema.feedback where variable_name = 'Cpu_count'`)
{
  --skip Needs at least 4 CPUs
}
