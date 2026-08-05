--disable_query_log
eval CREATE OR REPLACE SERVER `mock/ada` FOREIGN DATA WRAPPER openai OPTIONS
  (model 'text-embedding-ada-002',
   url 'http://127.0.0.1:$AI_EMBED_MOCK_PORT/openai');
eval CREATE OR REPLACE SERVER `mock/small` FOREIGN DATA WRAPPER openai OPTIONS
  (model 'text-embedding-3-small',
   url 'http://127.0.0.1:$AI_EMBED_MOCK_PORT/openai');
--enable_query_log
