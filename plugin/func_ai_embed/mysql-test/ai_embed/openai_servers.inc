# Replace INSERT_TOKEN_HERE with your API key to run the live OpenAI tests.
--let $OPENAI_API_KEY= INSERT_TOKEN_HERE
if (`SELECT '$OPENAI_API_KEY' = 'INSERT_TOKEN_HERE'`)
{
  skip No OpenAI API key in openai_servers.inc;
}
--disable_query_log
eval CREATE OR REPLACE SERVER openai FOREIGN DATA WRAPPER openai OPTIONS
  (model 'text-embedding-ada-002', api_key '$OPENAI_API_KEY');
--enable_query_log
