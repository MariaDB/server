/*
   Copyright (c) 2025, MariaDB Corporation
   Copyright (c) 2026, MariaDB Foundation

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; version 2 of the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA */

/**
  @file
  AI_EMBED(source[, server]) is an extensible, general-purpose SQL function
  for generating AI embeddings. Service profiles are defined with
  CREATE SERVER <server_name> FOREIGN DATA WRAPPER <api_name>.
  The result uses MariaDB's binary VECTOR representation.

  Configuration, transport and service errors, including invalid embedding
  responses, are reported as SQL errors. In the absence of errors, NULL is
  returned only when source is NULL.

  Configuration is read with get_server_by_name() on first use of each server
  name in an Item for the current query_id. ALTER SERVER and DROP SERVER take
  effect on the next SQL execution, including generated expressions in cached
  TABLE instances. The full set of server options depends on the selected API.

  A simple configuration example for OpenAI:
  @code{.sql}
  CREATE SERVER main FOREIGN DATA WRAPPER openai
    OPTIONS (model 'text-embedding-3-small', api_key 'YOUR_API_KEY');
  SET ai_embed_default_server='main';
  @endcode

  ai_embed_default_server is a session system variable naming the server used
  when the second argument is omitted or NULL.

  ai_embed_apis is a read-only system variable that lists the available API
  names as a JSON array.

  Status variables Ai_embed_calls and Ai_embed_vectors_generated count
  AI_EMBED() evaluations and successfully generated vectors, respectively.
  Ai_embed_calls includes evaluations that return NULL or an error.
  Both counters are shared by all sessions.

  @par API implementations
  Class API is the transport-independent interface and base class for all API
  implementations.

  Class API_rest implements REST communication using HTTP POST and JSON.
  Its current implementation targets OpenAI-compatible embedding services.
  The class can be extended to support other REST APIs.

  APIs is a static array of pointers to registered API instances. A server's
  foreign data wrapper selects an instance from this array by its name.
  The gemini-openai and openai instances use the same OpenAI-compatible protocol
  with different default URLs.

  @par Profile configuration
  Class Profile associates a server name with an API and API-specific
  configuration.

  Class Profiles loads and validates server profiles and caches them
  for the current query_id.

  @par Execution state
  Class API_ctx is the base class for API execution state associated with an
  AI_EMBED() instance. It can hold reusable buffers to avoid repeated memory
  allocations.

  Class API_rest_ctx provides execution state for API_rest.

  @par Adding an API
  There are three ways to extend APIs:

  1. For a service using OpenAI-compatible requests and authentication, add
     an API_rest instance with a different default URL or embedding/error
     JSON paths. No new classes are needed. For example, a service returning
     the embedding at $.result.embedding could use:
     @code
     static API_rest api_example(
         "example"_LEX_CSTRING,
         USTRING_WITH_LEN("$.result.embedding"),
         USTRING_WITH_LEN("$.error.message"),
         "https://embeddings.example/v1/embeddings"_LEX_CSTRING);
     @endcode

  2. For a REST service with different authentication or request formats,
     such as the native Gemini API, derive from API_rest. The extension point is
     API_rest::service_request(); overriding it should suffice when the existing
     JSON embedding conversion can be reused. Override create_profile() and
     create_ctx() if custom configuration or execution state is needed.

  3. For a different kind of API, such as one accessed through an SDK, derive
     directly from API and implement embed(), create_profile() and create_ctx().

  Register each new implementation in APIs.

  Class Item_func_ai_embed implements the SQL function. It is intended to be
  generic enough to support new APIs without requiring changes to this class.
*/

#define MYSQL_SERVER

#include <my_global.h>
#include <sql_class.h>
#include <mysql/plugin_function.h>
#include <curl/curl.h>
#include "sql_type_vector.h"
#include "json_lib.h"
#include "sql_servers.h"
#include "create_options.h"
#include <array>


static ulonglong calls= 0;
static ulonglong vectors_generated= 0;

static SHOW_VAR status_variables[]=
{
  { "vectors_generated", (char *) &vectors_generated, SHOW_LONGLONG },
  { "calls", (char *) &calls, SHOW_LONGLONG },
  { NullS, NullS, SHOW_LONG }
};


static char *apis_json;

static MYSQL_SYSVAR_STR(apis, apis_json,
  PLUGIN_VAR_READONLY | PLUGIN_VAR_NOCMDOPT,
  "Available embedding APIs as a JSON array",
  nullptr, nullptr, nullptr);


static MYSQL_THDVAR_STR(default_server,
  PLUGIN_VAR_OPCMDARG | PLUGIN_VAR_MEMALLOC,
  "Default server for AI_EMBED when its server argument is omitted or NULL",
  nullptr, nullptr, nullptr);

static struct st_mysql_sys_var* system_variables[]= {
  MYSQL_SYSVAR(default_server),
  MYSQL_SYSVAR(apis),
  nullptr
};


class Profile: public Sql_alloc, public ilist_node<>
{
public:
  LEX_CSTRING name;
  class API *api;
  ulonglong max_source_size;
  void *config;

  Profile(const LEX_CSTRING &n, API *a, ulonglong m, void *c):
    name(n), api(a), max_source_size(m), config(c) {}
};


class API_ctx
{
public:
  virtual ~API_ctx() {}
};


class API_rest_ctx: public API_ctx
{
  struct append_response_chunk_arg
  {
    String *buf;
    ulonglong max_response_size;
  };

  int json_stack_buf[JSON_DEPTH_DEFAULT];
  int json_depth_buf[JSON_DEPTH_DEFAULT];
  MEM_ROOT mem_root;


  static int check_killed(void *arg, curl_off_t, curl_off_t, curl_off_t,
                          curl_off_t)
  {
    THD *thd= static_cast<THD*>(arg);
    DEBUG_SYNC(thd, "ai_embed_check_killed");
    return thd->check_killed();
  }


  static size_t append_response_chunk(char *ptr, size_t size, size_t nmemb,
                                      void *userdata)
  {
    append_response_chunk_arg *arg=
      static_cast<append_response_chunk_arg *>(userdata);
    size_t chunk_size= size * nmemb;
    String *buf= arg->buf;
    if (chunk_size >= arg->max_response_size - buf->length())
    {
      my_printf_error(ER_UNKNOWN_ERROR,
                      "AI_EMBED: Embedding service response reached the "
                      "size limit of %llu bytes", MYF(0), arg->max_response_size);
      return 0;
    }
    return buf->append(ptr, chunk_size, buf->charset()) ? 0 : chunk_size;
  }

public:
  append_response_chunk_arg arg;
  String request_buf;
  String response_buf;
  CURL *curl;
  char error_buf[CURL_ERROR_SIZE];
  json_engine_t je;
  MEM_ROOT_DYNAMIC_ARRAY json_depth_array;


  API_rest_ctx()
  {
    init_sql_alloc(PSI_NOT_INSTRUMENTED, &mem_root, 4096, 0, MYF(0));
    mem_root_dynamic_array_init(&mem_root, PSI_INSTRUMENT_MEM,
                                &je.stack, sizeof(int), json_stack_buf,
                                JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
    mem_root_dynamic_array_init(&mem_root, PSI_INSTRUMENT_MEM,
                                &json_depth_array, sizeof(int), json_depth_buf,
                                JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));

    if (!(curl= curl_easy_init()))
    {
      my_printf_error(ER_UNKNOWN_ERROR,
                      "AI_EMBED: Failed to initialize HTTP request", MYF(0));
      return;
    }

    CURLcode curl_code;
    if ((curl_code= curl_easy_setopt(curl, CURLOPT_ERRORBUFFER,
                                     error_buf)) != CURLE_OK ||
        (curl_code= curl_easy_setopt(curl, CURLOPT_NOSIGNAL,
                                     1L)) != CURLE_OK ||
#if LIBCURL_VERSION_NUM >= 0x075500
        (curl_code= curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR,
                                     "http,https")) != CURLE_OK ||
#else
        (curl_code= curl_easy_setopt(curl, CURLOPT_PROTOCOLS,
                                     (long) (CURLPROTO_HTTP |
                                             CURLPROTO_HTTPS))) != CURLE_OK ||
#endif
        (curl_code= curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE,
                                     1L)) != CURLE_OK ||
        (curl_code= curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION,
                                     append_response_chunk)) != CURLE_OK ||
        (curl_code= curl_easy_setopt(curl, CURLOPT_WRITEDATA,
                                     &arg)) != CURLE_OK ||
        (curl_code= curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
                                     check_killed)) != CURLE_OK ||
        (curl_code= curl_easy_setopt(curl, CURLOPT_NOPROGRESS,
                                     0L)) != CURLE_OK)
    {
      my_printf_error(ER_UNKNOWN_ERROR,
                      "AI_EMBED: Failed to configure HTTP request "
                      "(curl error %u) - %s", MYF(0), (uint) curl_code,
                      curl_easy_strerror(curl_code));
      curl_easy_cleanup(curl);
      curl= nullptr;
    }
  }
  ~API_rest_ctx()
  {
    free_root(&mem_root, MYF(0));
    curl_easy_cleanup(curl);
  }
};


class API
{
  LEX_CSTRING name;

public:
  API(const LEX_CSTRING &n): name(n) {}
  virtual ~API() {}

  const LEX_CSTRING &get_name() const { return name; }

  bool eq(const LEX_CSTRING &n) const
  {
    return system_charset_info->streq(name, n);
  }


  /** Create a profile on mem_root, or report an error and return nullptr. */
  virtual Profile *create_profile(THD *thd, MEM_ROOT *mem_root,
                                  const LEX_CSTRING &name,
                                  engine_option_value *options)= 0;


  /** Create a context for this API, or return nullptr on failure. */
  virtual API_ctx *create_ctx()= 0;


  /**
    Generate an embedding for the source data using the specified profile.

    The result uses the binary character set and contains IEEE 754
    single-precision values in little-endian byte order. Its length must be
    a multiple of sizeof(float). The caller checks that it is non-empty
    and valid as a VECTOR.

    @param[in,out] ctx
      Context created by this API. May be reused for subsequent calls.
    @param[in] source
      Source data, which may be text or binary, as supported by the API.
    @param[in] profile
      Profile defining the API configuration.
    @param[out] result_buf
      Caller-owned destination buffer, empty on entry and using the binary
      character set. Must not share storage with source or profile settings.
      On error, it may contain a partial result.

    @retval result_buf  The buffer containing the generated embedding.
    @retval nullptr     An error occurred and has been reported.
  */
  virtual String *embed(API_ctx *ctx, String *source, const Profile *profile,
                        String *result_buf)= 0;
};


class API_rest: public API
{
  json_path_step_t embedding_path_steps[JSON_DEPTH_DEFAULT];
  json_path_step_t error_path_steps[JSON_DEPTH_DEFAULT];

protected:
  struct Config
  {
    LEX_CSTRING url;
    LEX_CSTRING model;
    LEX_CSTRING api_key;
    ulonglong max_source_size;
    ulonglong max_response_size;
    ulonglong request_timeout;
  };

  CHARSET_INFO *cs;
  LEX_CSTRING default_url;
  json_path_t embedding_path;
  json_path_t error_path;

  static int add_header(struct curl_slist **list, const char *string)
  {
    if (struct curl_slist *tmp= curl_slist_append(*list, string))
    {
      *list= tmp;
      return 0;
    }
    my_printf_error(ER_UNKNOWN_ERROR,
                    "AI_EMBED: Failed to allocate HTTP request headers",
                    MYF(0));
    return 1;
  }


  static int append_escaped(String *dst, const String *src, const char *what)
  {
    int escaped_length=
      json_escape(src->charset(),
                  reinterpret_cast<const uchar*>(src->ptr()),
                  reinterpret_cast<const uchar*>(src->ptr()) + src->length(),
                  dst->charset(),
                  reinterpret_cast<uchar*>(const_cast<char*>(dst->end())),
                  reinterpret_cast<uchar*>(const_cast<char*>(dst->ptr())) +
                  dst->alloced_length());
    if (escaped_length < 0)
    {
      if (escaped_length == JSON_ERROR_ILLEGAL_SYMBOL)
      {
        my_printf_error(ER_UNKNOWN_ERROR,
                        "AI_EMBED: Failed to convert %s from %s to UTF-8",
                        MYF(0), what, src->charset()->cs_name.str);
      }
      else
      {
        my_printf_error(ER_UNKNOWN_ERROR,
                        "AI_EMBED: Failed to serialize %s as JSON",
                        MYF(0), what);
        DBUG_ABORT();
      }
      return 1;
    }
    dst->length(dst->length() + escaped_length);
    return 0;
  }


  /**
    Perform an embedding service request.

    The current implementation targets OpenAI-compatible embedding services.
    Prepare the JSON body and headers and send the request. Source is
    converted to UTF-8 and escaped as a JSON string, as is the model from
    the server options. HTTP statuses other than 200 report a service
    error, including the decoded JSON string at error_path when available.

    @param[in,out] ctx
      API context providing reusable request and response buffers and the
      JSON parser. On success, response_buf contains the complete response;
      the caller locates and converts the embedding. On error, the buffers
      may contain partial data.
    @param[in] profile
      Profile defining the API configuration.
    @param[in] source
      Source data to place in the input field.

    Input strings must not share storage with the context buffers.

    @retval 0  An HTTP 200 response was received in ctx->response_buf.
    @retval 1  An error occurred and has been reported.
  */
  virtual int service_request(API_rest_ctx *ctx, const Profile *profile,
                              const String *source)
  {
    const Config *config= static_cast<const Config *>(profile->config);
    String model(config->model.str, config->model.length, system_charset_info);
    String *request_buf= &ctx->request_buf;
    String *response_buf= &ctx->response_buf;
    struct curl_slist *headers= nullptr;
    int64_t buf_size= (static_cast<int64_t>(source->length()) /
                       source->charset()->mbminlen + model.length() + 128) * 12;
    long http_status;
    int rc= 1;

    /* json_escape() returns the number of bytes written as an int. */
    if (buf_size > std::numeric_limits<int>::max())
    {
      my_printf_error(ER_UNKNOWN_ERROR,
                      "AI_EMBED: Request body is too large", MYF(0));
      return 1;
    }

    response_buf->length(0);
    response_buf->set_charset(cs);
    request_buf->length(0);
    request_buf->set_charset(cs);
    if (request_buf->reserve(static_cast<size_t>(buf_size)))
      return 1;

    if (config->api_key.str)
    {
      if (request_buf->append(STRING_WITH_LEN("Authorization: Bearer ")) ||
          request_buf->append(config->api_key, system_charset_info) ||
          add_header(&headers, request_buf->c_ptr()))
        return 1;
      request_buf->length(0);
    }

    if (add_header(&headers, "Content-Type: application/json; charset=utf-8") ||
        request_buf->append(STRING_WITH_LEN("{\"input\": \"")) ||
        append_escaped(request_buf, source, "source data") ||
        request_buf->append(STRING_WITH_LEN("\", \"model\": \"")) ||
        append_escaped(request_buf, &model, "model") ||
        request_buf->append(STRING_WITH_LEN("\", \"encoding_format\": "
                                            "\"float\"}")) ||
        http_request(ctx, config->url.str, config->request_timeout,
                     config->max_response_size, headers, request_buf,
                     response_buf, &http_status))
      goto cleanup;

    if (http_status != 200)
    {
      if (!find_json_value(ctx, response_buf, &error_path, false) &&
          ctx->je.value_type == JSON_VALUE_STRING)
      {
        request_buf->length(0);
        if (request_buf->reserve(ctx->je.value_len))
          goto cleanup;
        uchar *message= reinterpret_cast<uchar *>(request_buf->c_ptr());
        int message_length= json_unescape(response_buf->charset(),
                                          ctx->je.value,
                                          ctx->je.value + ctx->je.value_len,
                                          request_buf->charset(), message,
                                          message + ctx->je.value_len);
        if (message_length >= 0)
        {
          /* Server diagnostics must not end with a newline. */
          while (message_length && (message[message_length - 1] == '\r' ||
                                    message[message_length - 1] == '\n'))
            message_length--;
          request_buf->length(message_length);
          my_printf_error(ER_UNKNOWN_ERROR,
                          "AI_EMBED: Embedding service returned an error "
                          "(HTTP status %ld) - %s", MYF(0), http_status,
                          ErrConvString(request_buf).ptr());
          goto cleanup;
        }
      }
      my_printf_error(ER_UNKNOWN_ERROR,
                      "AI_EMBED: Embedding service returned an error "
                      "(HTTP status %ld)", MYF(0), http_status);
      goto cleanup;
    }
    rc= 0;

  cleanup:
    curl_slist_free_all(headers);
    return rc;
  }


  /**
    Send a request with a prepared body and headers using HTTP POST.

    Only HTTP and HTTPS are allowed.
    The transfer is aborted when the response body reaches its size limit.

    @param[in,out] ctx
      API context owning the reusable HTTP handle and transfer state.
    @param[in] url
      Destination URL.
    @param[in] request_timeout
      Request timeout in seconds.
    @param[in] max_response_size
      Response size limit in bytes.
    @param[in] headers
      Request headers, or nullptr if none. The caller owns the list and
      must keep it valid until the function returns.
    @param[in] request_body
      Request body sent as-is, without character set conversion. The caller
      must keep its contents valid until the function returns.
    @param[out] response_buf
      Buffer for the response body, which must be empty on entry and must
      not share storage with request_body. Bytes are appended without
      character set conversion; the buffer's character set is left unchanged.
    @param[out] http_status
      HTTP response status code, valid only on success.

    @retval 0  The HTTP exchange completed. http_status and response_buf
               contain the service response, including HTTP error responses.
    @retval 1  The HTTP exchange failed or was interrupted. Errors are reported
               through the thread's diagnostics. response_buf may contain a
               partial response and http_status must be ignored.
  */
  static int http_request(API_rest_ctx *ctx, const char *url,
                          ulonglong request_timeout,
                          ulonglong max_response_size,
                          struct curl_slist *headers,
                          const String *request_body, String *response_buf,
                          long *http_status)
  {
    THD *thd= current_thd;
    CURL *curl= ctx->curl;
    CURLcode curl_code;

    DBUG_ASSERT(!response_buf->length());

    ctx->arg= { response_buf, max_response_size };
    ctx->error_buf[0]= 0;

    if ((curl_code= curl_easy_setopt(curl, CURLOPT_URL, url)) != CURLE_OK ||
        (curl_code= curl_easy_setopt(curl, CURLOPT_TIMEOUT,
                            static_cast<long>(request_timeout))) !=
                                       CURLE_OK ||
        (curl_code= curl_easy_setopt(curl, CURLOPT_POSTFIELDS,
                                     request_body->ptr())) != CURLE_OK ||
        (curl_code= curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE,
                                     (curl_off_t) request_body->length())) !=
                                       CURLE_OK ||
        (curl_code= curl_easy_setopt(curl, CURLOPT_XFERINFODATA,
                                     thd)) != CURLE_OK ||
        (curl_code= curl_easy_setopt(curl, CURLOPT_HTTPHEADER,
                                     headers)) != CURLE_OK)
    {
      my_printf_error(ER_UNKNOWN_ERROR,
                      "AI_EMBED: Failed to configure HTTP request "
                      "(curl error %u) - %s", MYF(0), (uint) curl_code,
                      curl_easy_strerror(curl_code));
      goto cleanup;
    }

    curl_code= curl_easy_perform(curl);
    if (curl_code != CURLE_OK)
    {
      if (!thd->is_killed() && !thd->is_error())
      {
        my_printf_error(ER_UNKNOWN_ERROR,
                        "AI_EMBED: HTTP request to embedding service failed "
                        "(curl error %u) - %s",
                        MYF(0), (uint) curl_code,
                        ctx->error_buf[0] ? ctx->error_buf
                                          : curl_easy_strerror(curl_code));
      }
      goto cleanup;
    }

    curl_code= curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, http_status);
    if (curl_code != CURLE_OK)
    {
      my_printf_error(ER_UNKNOWN_ERROR,
                      "AI_EMBED: Failed to obtain HTTP response status "
                      "(curl error %u) - %s", MYF(0), (uint) curl_code,
                      curl_easy_strerror(curl_code));
      goto cleanup;
    }

  cleanup:
    return curl_code == CURLE_OK ? 0 : 1;
  }


  /**
    Find the first value matching a JSON path in a service response.

    The search starts at the beginning of @p response on every call.
    On success, ctx->je is positioned at the matching value for the
    caller to process.

    @param[in,out] ctx
      API context used for the search.
    @param[in] response
      JSON response to search.
    @param[in] path
      Parsed JSON path to locate.
    @param[in] report_errors
      Whether to report missing paths and JSON parsing errors.

    @retval 0  The JSON engine is positioned at a matching value.
    @retval 1  No matching value was found or parsing failed. An error is
               reported if @p report_errors is true.
  */
  static int find_json_value(API_rest_ctx *ctx, const String *response,
                             const json_path_t *path, bool report_errors= true)
  {
    json_engine_t *je= &ctx->je;
    const json_path_step_t *current_path_step=
      reinterpret_cast<const json_path_step_t*>(path->steps.buffer);

    if (json_scan_start(je, response->charset(),
                        reinterpret_cast<const uchar *>(response->ptr()),
                        reinterpret_cast<const uchar *>(response->end())))
    {
      if (report_errors)
      {
        my_printf_error(ER_UNKNOWN_ERROR,
                        "AI_EMBED: Failed to initialize JSON parser for the "
                        "embedding service response", MYF(0));
      }
      return 1;
    }
    if (json_find_path(je, path, &current_path_step, &ctx->json_depth_array))
    {
      if (report_errors)
      {
        if (je->s.error)
        {
          my_printf_error(ER_UNKNOWN_ERROR,
                          "AI_EMBED: Embedding service response contains "
                          "malformed JSON",
                          MYF(0));
        }
        else
        {
          my_printf_error(
              ER_UNKNOWN_ERROR,
              "AI_EMBED: Embedding service response does not contain "
              "a value at the expected JSON path",
              MYF(0));
        }
      }
      return 1;
    }
    if (json_read_value(je))
    {
      if (report_errors)
      {
        my_printf_error(ER_UNKNOWN_ERROR,
                        "AI_EMBED: Embedding service response contains a "
                        "malformed value at the expected JSON path",
                        MYF(0));
      }
      return 1;
    }
    return 0;
  }


  /**
    Convert an embedding represented as a JSON array of floating-point
    numbers to binary VECTOR representation.

    The JSON engine must be positioned at the beginning of an
    array of JSON numbers. Each number is converted to an IEEE 754
    single-precision value and stored in @p result_buf in little-endian
    byte order. The caller must validate the resulting buffer as a VECTOR.

    @param[in,out] je
      JSON engine positioned at the beginning of the embedding array.
      On success, it is positioned at the end of the array.
    @param[out] result_buf
      Destination buffer, which must be empty on entry and use the binary
      character set. On success, it contains the converted float values.
      On error, it may contain a partial result.

    @retval result_buf  The embedding was converted successfully.
    @retval nullptr     The embedding was invalid or the destination buffer
                        could not be extended. An error has been reported.
  */
  static String *float_embedding_to_vector(json_engine_t *je,
                                           String *result_buf)
  {
    DBUG_ASSERT(!result_buf->length());
    DBUG_ASSERT(result_buf->charset() == &my_charset_bin);
    if (je->value_type != JSON_VALUE_ARRAY)
    {
      my_printf_error(ER_UNKNOWN_ERROR,
                      "AI_EMBED: Embedding service returned an embedding "
                      "that is not an array", MYF(0));
      return nullptr;
    }
    DBUG_ASSERT(je->state == JST_ARRAY_START);

    for (;;)
    {
      if (json_scan_next(je))
      {
        my_printf_error(ER_UNKNOWN_ERROR,
                        "AI_EMBED: Embedding service returned a malformed "
                        "embedding array", MYF(0));
        return nullptr;
      }
      if (je->state != JST_VALUE)
      {
        DBUG_ASSERT(je->state == JST_ARRAY_END);
        break;
      }
      if (json_read_value(je))
      {
        my_printf_error(ER_UNKNOWN_ERROR,
                        "AI_EMBED: Embedding service returned a malformed "
                        "embedding element", MYF(0));
        return nullptr;
      }
      if (je->value_type != JSON_VALUE_NUMBER)
      {
        my_printf_error(ER_UNKNOWN_ERROR,
                        "AI_EMBED: Embedding service returned a non-numeric "
                        "embedding element", MYF(0));
        return nullptr;
      }

      int error;
      char *end;
      double value= je->s.cs->strntod((char*) je->value_begin, je->value_len,
                                      &end, &error);
      if (error ||
          end != (char*) je->value_begin + je->value_len ||
          value < static_cast<double>(std::numeric_limits<float>::lowest()) ||
          value > static_cast<double>(std::numeric_limits<float>::max()))
      {
        my_printf_error(ER_UNKNOWN_ERROR,
                        "AI_EMBED: Embedding service returned an invalid "
                        "numeric embedding element", MYF(0));
        return nullptr;
      }

      float f= static_cast<float>(value);
      char f_bin[4];
      DBUG_ASSERT(std::isfinite(value));
      float4store(f_bin, f);
      if (result_buf->append(f_bin, sizeof(f_bin)))
        return nullptr;
    }
    return result_buf;
  }

public:
  API_rest(const LEX_CSTRING &n, const uchar *emb_path, size_t emb_path_len,
           const uchar *err_path, size_t err_path_len,
           const LEX_CSTRING &url,
           CHARSET_INFO *c= &my_charset_utf8mb4_bin):
    API(n), cs(c), default_url(url)
  {
    mem_root_dynamic_array_init(nullptr, PSI_INSTRUMENT_MEM,
                                &embedding_path.steps, sizeof(json_path_step_t),
                                &embedding_path_steps, JSON_DEPTH_DEFAULT, 0,
                                MYF(MY_BUFFER_NO_RESIZE));
    if (json_path_setup(&embedding_path, cs, emb_path, emb_path + emb_path_len))
      DBUG_ABORT();
    DBUG_ASSERT(!embedding_path.s.error);
    mem_root_dynamic_array_init(nullptr, PSI_INSTRUMENT_MEM,
                                &error_path.steps, sizeof(json_path_step_t),
                                &error_path_steps, JSON_DEPTH_DEFAULT, 0,
                                MYF(MY_BUFFER_NO_RESIZE));
    if (json_path_setup(&error_path, cs, err_path, err_path + err_path_len))
      DBUG_ABORT();
    DBUG_ASSERT(!error_path.s.error);
  }


  Profile *create_profile(THD *thd, MEM_ROOT *mem_root, const LEX_CSTRING &name,
                          engine_option_value *options) override
  {
    static ha_create_table_option rules[]=
    {
      HA_xOPTION_STRING("url", Config, url.str),
      HA_xOPTION_STRING("model", Config, model.str),
      HA_xOPTION_STRING("api_key", Config, api_key.str),
      HA_xOPTION_NUMBER("max_source_size", Config,
                        max_source_size, UINT_MAX32, 0, UINT_MAX32, 1),
      HA_xOPTION_NUMBER("max_response_size", Config,
                        max_response_size, 1024 * 1024, 0, INT_MAX32, 1),
      /* Older libcurl may reject timeouts > INT_MAX / 1000 seconds. */
      HA_xOPTION_NUMBER("request_timeout", Config,
                        request_timeout, 300, 0, INT_MAX32 / 1000 - 1, 1),
      HA_xOPTION_END
    };
    Config *config= nullptr;
    if (parse_option_list(thd, &config, &options, rules, false,
                          mem_root))
      return nullptr;

    if (config->url.str)
      config->url.length= strlen(config->url.str);
    else
      config->url= default_url;

    if (!config->model.str)
    {
      my_printf_error(ER_UNKNOWN_ERROR,
                      "AI_EMBED: Server '%s' requires setting 'model'",
                      MYF(0), name.str);
      return nullptr;
    }
    config->model.length= strlen(config->model.str);

    if (config->api_key.str)
    {
      size_t token_length= strspn(config->api_key.str,
                                  "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                  "abcdefghijklmnopqrstuvwxyz"
                                  "0123456789-._~+/");
      if (!token_length ||
          config->api_key.str[token_length +
                              strspn(config->api_key.str + token_length, "=")])
      {
        my_printf_error(ER_UNKNOWN_ERROR,
                        "AI_EMBED: Setting 'api_key' for server '%s' "
                        "must be a valid Bearer token", MYF(0), name.str);
        return nullptr;
      }
      config->api_key.length= strlen(config->api_key.str);
    }
    else
      config->api_key.length= 0;

    return new (mem_root) Profile(name, this, config->max_source_size, config);
  }


  API_ctx *create_ctx() override
  {
    API_rest_ctx *ctx= new API_rest_ctx;
    if (ctx && !ctx->curl)
    {
      delete ctx;
      return nullptr;
    }
    return ctx;
  }


  String *embed(API_ctx *api_ctx, String *source, const Profile *profile,
                String *result_buf) override
  {
    API_rest_ctx *ctx= static_cast<API_rest_ctx*>(api_ctx);

    DBUG_ASSERT(profile->api == this);
    if (service_request(ctx, profile, source))
      return nullptr;
    if (find_json_value(ctx, &ctx->response_buf, &embedding_path))
      return nullptr;
    return float_embedding_to_vector(&ctx->je, result_buf);
  }
};


static API_rest api_gemini_openai(
    "gemini-openai"_LEX_CSTRING,
    USTRING_WITH_LEN("$.data[0].embedding"),
    USTRING_WITH_LEN("$.error.message"),
    "https://generativelanguage.googleapis.com/v1beta/"
    "openai/embeddings"_LEX_CSTRING);

static API_rest api_openai(
    "openai"_LEX_CSTRING,
    USTRING_WITH_LEN("$.data[0].embedding"),
    USTRING_WITH_LEN("$.error.message"),
    "https://api.openai.com/v1/embeddings"_LEX_CSTRING);

static const std::array<API*, 2> APIs=
{
  { &api_gemini_openai, &api_openai }
};


class Profiles
{
  MEM_ROOT mem_root;
  ilist<Profile> entries;
  query_id_t query_id= -1;

  const Profile *load(THD *thd, const char *name)
  {
    FOREIGN_SERVER server;
    if (!get_server_by_name(&mem_root, name, &server))
    {
      if (!thd->is_error())
        my_printf_error(ER_UNKNOWN_ERROR,
                        "AI_EMBED: Unknown server '%s'", MYF(0), name);
      return nullptr;
    }
    LEX_CSTRING api_name= { server.scheme, strlen(server.scheme) };
    API *api= nullptr;
    for (API *entry: APIs)
    {
      if (entry->eq(api_name))
      {
        api= entry;
        break;
      }
    }
    if (!api)
    {
      my_printf_error(ER_UNKNOWN_ERROR,
                      "AI_EMBED: Unknown API '%s' for server '%s'", MYF(0),
                      api_name.str, server.server_name);
      return nullptr;
    }
    if (Profile *profile= api->create_profile(thd, &mem_root,
                                              { server.server_name,
                                                server.server_name_length },
                                              server.option_list))
    {
      entries.push_back(*profile);
      return profile;
    }
    return nullptr;
  }

public:
  Profiles()
  {
    init_sql_alloc(PSI_NOT_INSTRUMENTED, &mem_root, 4096, 0, MYF(0));
  }
  ~Profiles() { reset(); }


  Profiles(const Profiles&)= delete;
  Profiles &operator=(const Profiles&)= delete;


  void reset()
  {
    while (!entries.empty())
    {
      Profile *profile= &entries.front();
      entries.pop_front();
      delete profile;
    }
    free_root(&mem_root, MYF(0));
  }


  const Profile *get(THD *thd, const LEX_CSTRING &name)
  {
    if (query_id != thd->query_id)
    {
      reset();
      query_id= thd->query_id;
    }
    for (const Profile &profile: entries)
    {
      if (system_charset_info->streq(profile.name, name))
        return &profile;
    }
    return load(thd, name.str);
  }
};


class Item_func_ai_embed: public Item_str_func
{
  Profiles profiles;
  API *api= nullptr;
  API_ctx *ctx= nullptr;
  String source_buf;

public:
  Item_func_ai_embed(THD *thd, List<Item> &args):
    Item_str_func(thd, args)
  {
    decimals= 0;
    collation.set(&my_charset_bin);
    max_length= MAX_BLOB_WIDTH;
    set_maybe_null();
  }


  Item_func_ai_embed(const Item_func_ai_embed &other):
    Item_str_func(other) {}


  virtual ~Item_func_ai_embed()
  {
    DBUG_ASSERT(!api);
    DBUG_ASSERT(!ctx);
  }


  bool check_vcol_func_processor(void *arg) override
  {
    const auto *res=
      static_cast<const Item::vcol_func_processor_result *>(arg);
    if (res->vcol_type == VCOL_GENERATED_VIRTUAL_INDEXED)
      return mark_unsupported_function(func_name(), "()", arg, VCOL_IMPOSSIBLE);
    return false;
  }


  bool fix_length_and_dec(THD *) override
  {
    DBUG_ASSERT(!api);
    DBUG_ASSERT(!ctx);
    return false;
  }


  /* A NULL server argument selects the session default server. */
  table_map not_null_tables() const override
  {
    return args[0]->not_null_tables();
  }


  bool find_not_null_fields(table_map allowed) override
  {
    return !(used_tables() & ~allowed) && args[0]->find_not_null_fields(allowed);
  }


  void cleanup() override
  {
    delete ctx;
    ctx= nullptr;
    api= nullptr;
    Item_str_func::cleanup();
  }


  String *val_str(String *buf) final
  {
    THD *thd= current_thd;
    const Profile *profile;
    String *source;
    String *server_name= nullptr;
    String *result;

    calls++;
    null_value= true;

    if (arg_count == 2)
    {
      server_name= args[1]->val_str(buf);
      if (thd->is_error())
        return nullptr;
    }

    if (server_name)
    {
      uint errors;
      if (source_buf.copy(server_name, system_charset_info, &errors))
        return nullptr;
      if (errors)
      {
        my_printf_error(ER_UNKNOWN_ERROR,
                        "AI_EMBED: Failed to convert server name from %s "
                        "to UTF-8", MYF(0),
                        server_name->charset()->cs_name.str);
        return nullptr;
      }
      if (memchr(source_buf.ptr(), 0, source_buf.length()))
      {
        my_printf_error(ER_UNKNOWN_ERROR,
                        "AI_EMBED: Server name must not contain NUL bytes",
                        MYF(0));
        return nullptr;
      }
      /* source_buf.copy() does not always NUL-terminate the string. */
      if (source_buf.reserve(0))
        return nullptr;
      profile= profiles.get(thd, source_buf.to_lex_cstring());
    }
    else
    {
      const char *default_server= THDVAR(thd, default_server);
      if (!default_server)
      {
        my_printf_error(ER_UNKNOWN_ERROR,
                        "AI_EMBED: No default server is configured", MYF(0));
        return nullptr;
      }
      profile= profiles.get(thd, { default_server, strlen(default_server) });
    }

    if (!profile)
      return nullptr;

    if (!(source= args[0]->val_str(&source_buf)))
      return nullptr;

    if (source->length() > profile->max_source_size)
    {
      my_printf_error(ER_UNKNOWN_ERROR,
                      "AI_EMBED: Source data exceeds the size limit "
                      "of %llu bytes", MYF(0), profile->max_source_size);
      return nullptr;
    }

    if (api != profile->api)
    {
      api= profile->api;
      delete ctx;
      if (!(ctx= api->create_ctx()))
      {
        api= nullptr;
        return nullptr;
      }
    }

    buf->set_charset(&my_charset_bin);
    buf->length(0);
    if (!(result= api->embed(ctx, source, profile, buf)))
      return nullptr;

    if (!result->length())
    {
      my_printf_error(ER_UNKNOWN_ERROR,
                      "AI_EMBED: Embedding service returned an empty "
                      "embedding vector", MYF(0));
      return nullptr;
    }

    DBUG_ASSERT(!(result->length() % sizeof(float)));
    if (!Type_handler_vector::is_valid(result->ptr(), result->length()))
    {
      my_printf_error(ER_UNKNOWN_ERROR,
                      "AI_EMBED: Embedding service returned an invalid "
                      "embedding vector", MYF(0));
      return nullptr;
    }

    vectors_generated++;
    null_value= false;
    return result;
  }

  bool is_expensive() override { return true; }
  bool is_expensive_processor(void *arg) override { return true; }


  LEX_CSTRING func_name_cstring() const override
  {
    static LEX_CSTRING name= "AI_EMBED"_LEX_CSTRING;
    return name;
  }
  Item *shallow_copy(THD *thd) const override
  {
    return get_item_copy<Item_func_ai_embed>(thd, this);
  }


  class Create_func: public Create_native_func
  {
  public:
    Item *create_native(THD *thd, const LEX_CSTRING *name,
                        List<Item> *args) override
    {
      if (!args || args->elements < 1 || args->elements > 2)
      {
        my_error(ER_WRONG_PARAMCOUNT_TO_NATIVE_FCT, MYF(0), name->str);
        return nullptr;
      }
      thd->lex->safe_to_cache_query= false;
      thd->lex->set_stmt_unsafe(LEX::BINLOG_STMT_UNSAFE_SYSTEM_FUNCTION);
      return new (thd->mem_root) Item_func_ai_embed(thd, *args);
    }
  };


  static Plugin_function *plugin_descriptor()
  {
    static Create_func creator;
    static Plugin_function descriptor(&creator);
    return &descriptor;
  }
};


static char *fill_ai_embed_apis()
{
  String buf;

  buf.set_charset(system_charset_info_for_i_s);
  if (buf.append('['))
    return nullptr;

  for (const API *api: APIs)
  {
    const LEX_CSTRING &name= api->get_name();

    if ((buf.length() > 1 && buf.append(',')) ||
        buf.append('"') ||
        buf.reserve(name.length * 12))
      return nullptr;

    int escaped_length=
      json_escape(system_charset_info,
                  reinterpret_cast<const uchar *>(name.str),
                  reinterpret_cast<const uchar *>(name.str) + name.length,
                  buf.charset(),
                  reinterpret_cast<uchar *>(const_cast<char *>(buf.end())),
                  reinterpret_cast<uchar *>(const_cast<char *>(buf.ptr())) +
                    buf.alloced_length());
    if (escaped_length < 0)
      return nullptr;
    buf.length(buf.length() + escaped_length);
    if (buf.append('"'))
      return nullptr;
  }
  if (buf.append(']') || buf.append('\0'))
    return nullptr;
  return buf.release();
}


/**
  At the time of writing, libcurl discourages use from dynamically unloadable
  modules. UNINSTALL PLUGIN may crash the server if it also unloads libcurl
  while resolver threads are still running. Global initialization and cleanup
  are thread-safe only when CURL_VERSION_THREADSAFE is reported. This feature
  was introduced in libcurl 7.84.0, but the version number alone does not
  guarantee its availability. Without this guarantee, concurrent
  INSTALL/UNINSTALL PLUGIN operations involving plugins that use libcurl may
  cause races or crashes.
*/
static int ai_embed_plugin_init(void*)
{
  if (!(apis_json= fill_ai_embed_apis()))
  {
    my_printf_error(ER_UNKNOWN_ERROR,
                    "AI_EMBED: Failed to initialize the available API list",
                    MYF(ME_ERROR_LOG));
    return 1;
  }

  CURLcode curl_code= curl_global_init(CURL_GLOBAL_DEFAULT);
  if (curl_code != CURLE_OK)
  {
    my_printf_error(ER_UNKNOWN_ERROR,
                    "AI_EMBED: Failed to initialize HTTP client "
                    "(curl error %u) - %s", MYF(ME_ERROR_LOG),
                    (uint) curl_code, curl_easy_strerror(curl_code));
    my_free(apis_json);
    return 1;
  }
  return 0;
}


static int ai_embed_plugin_deinit(void*)
{
  my_free(apis_json);
  curl_global_cleanup();
  return 0;
}


maria_declare_plugin(ai_embed)
{
  MariaDB_FUNCTION_PLUGIN,
  Item_func_ai_embed::plugin_descriptor(),
  "AI_EMBED",
  "Apostolis Stamatis",
  "AI_EMBED(source[, server]) generates embeddings using an external service",
  PLUGIN_LICENSE_GPL,
  ai_embed_plugin_init,
  ai_embed_plugin_deinit,
  0x0100,
  status_variables,
  system_variables,
  "1.0",
  MariaDB_PLUGIN_MATURITY_EXPERIMENTAL
}
maria_declare_plugin_end;
