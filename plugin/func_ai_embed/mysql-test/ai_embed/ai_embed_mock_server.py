import json
import sys
from http.server import BaseHTTPRequestHandler, HTTPServer


HOST = '127.0.0.1' # TODO: This should be configurable
PORT = int(sys.argv[1])
READY_FILENAME = sys.argv[2]

model_responses = {
    "text-embedding-ada-002": ({
        "Με τον όρο βάση δεδομένων εννοείται μια συλλογή από συστηματικά "
        "μορφοποιημένα δεδομένα στα οποία είναι δυνατή η ανάκτηση δεδομένων "
        "μέσω αναζήτησης κατ απαίτηση.": {"data": [{
            "embedding": [-0.020090735, 0.013981349, -0.011748308, -0.04993528],
        }]},
        "malformed_json": '{"data": ?}',
        "malformed_embedding_value": '{"data":[{"embedding":tru}]}',
        "malformed_embedding_array": '{"data":[{"embedding":[1 2]}]}',
        "malformed_embedding_element": '{"data":[{"embedding":[tru]}]}',
        "partially_parsed_embedding_element": '{"data":[{"embedding":[1e++2]}]}',
        "missing_embedding": '{}',
        "embedding_not_array": '{"data":[{"embedding":42}]}',
        "non_numeric_embedding_element": '{"data":[{"embedding":["x"]}]}',
        "invalid_numeric_embedding_element": '{"data":[{"embedding":[1e100]}]}',
        "empty_embedding": '{"data":[{"embedding":[]}]}',
        "invalid_embedding_vector": '{"data":[{"embedding":[1e30]}]}',
        "double_overflow": '{"data":[{"embedding":[1e309]}]}',
        "float_below_lowest": '{"data":[{"embedding":[-1e100]}]}',
        "a":            {"data": [{"embedding": [1,1]}]},
        "ab":           {"data": [{"embedding": [1,2]}]},
        "abc":          {"data": [{"embedding": [1,3]}]},
        "abbc":         {"data": [{"embedding": [1,4]}]},
    }, 200),
    "text-embedding-3-small": ({
        "a":            {"data": [{"embedding": [2,1]}]},
        "ab":           {"data": [{"embedding": [2,2]}]},
        "abc":          {"data": [{"embedding": [2,3]}]},
        "abbc":         {"data": [{"embedding": [2,4]}]},
    }, 200),
    "": ({
        "":             {"data": [{"embedding": [3,1]}]},
    }, 200),
    "é": ({
        "é":            {"data": [{"embedding": [4,1]}]},
        'é"\\\n\t\0😀': {"data": [{"embedding": [4,2]}]},
    }, 200),
    'model", "input": "abc': ({
        'é"\\\n\t\0😀': {"data": [{"embedding": [5,1]}]},
    }, 200),
    "error-response": ({
        "error_message_escapes": r'{"error":{"message":"line 1\nline 2\r\n\t\u0000\u0001 \"quoted\" \\tail \u00e9 \ud83d\ude00 suffix"}}',
        "error_message_unicode": '{"error":{"message":"é Ω 😀 suffix"}}',
        "error_message_trailing_newline": r'{"error":{"message":"failed\r\n\n"}}',
        "error_message_empty": '{"error":{"message":""}}',
        "error_message_not_string": '{"error":{"message":{"detail":"failed"}}}',
        "error_message_control": b'{"error":{"message":"before\n\t\x00after"}}',
        "error_message_invalid_utf8": b'{"error":{"message":"before \xff after"}}',
        "error_message_html": '<html>service\nunavailable</html>',
        "error_message_long": '{"error":{"message":"begin ' + 'x' * 1024 + ' tail"}}',
    }, 400),
}

def handle_request(path, headers, body):
    try:
        if path != "/openai":
            return '{"error": "Bad API endpoint or method"}', 404

        if headers.get('Content-Type') != 'application/json; charset=utf-8':
            return '{"error":{"message":"Unexpected Content-Type"}}', 415

        request = json.loads(body, object_pairs_hook=tuple)
        if (not isinstance(request, tuple) or
            [key for key, _ in request] !=
                ["input", "model", "encoding_format"]):
            return '{"error":{"message":"Unexpected request fields"}}', 400
        request = dict(request)

        if request["encoding_format"] != "float":
            return '{"error":{"message":"Unsupported encoding_format"}}', 400

        model = request["model"]
        if model not in model_responses:
             return json.dumps({"error": {
                "message": f"The model `{model}` does not exist "
                           "or you do not have access to it.",
                "type": "invalid_request_error",
                "code": "model_not_found",
            }}), 404
        model_data, status_code = model_responses[model]

        input = request["input"]
        if input not in model_data:
            print(f"Input {input!a} not found for model {model!a}.", flush=True)
            return '{"error": "Not Found"}', 400
        print(f"Input {input!a} found for model {model!a}.", flush=True)

        if headers.get('Authorization') == 'Bearer Az09-._~+/==':
            return '{"data":[{"embedding":[2]}]}', 200

        response = model_data[input]
        if isinstance(response, dict):
            response = json.dumps(response)
        return response, status_code

    except Exception as e:
        return json.dumps({"error": str(e)}), 500


class RequestHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    timeout = 10

    def do_POST(self):
        self.close_connection = True
        try:
            if self.headers.get("Transfer-Encoding"):
                self.send_error(501, "Transfer-Encoding is not supported")
                return

            try:
                length = int(self.headers.get("Content-Length", "-1"))
            except ValueError:
                length = -1
            if length < 0:
                self.send_error(400, "Missing or invalid Content-Length")
                return

            body = self.rfile.read(length)
            if len(body) != length:
                self.send_error(400, "Incomplete request body")
                return

            body, status_code = handle_request(self.path, self.headers, body)
            if isinstance(body, str):
                body = body.encode('utf-8')
            self.send_response(status_code)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(body)
        except OSError as error:
            self.log_error("Request failed: %s", error)


with HTTPServer((HOST, PORT), RequestHandler) as server:
    open(READY_FILENAME, 'w').close()
    print(f"Started mockup API server on PORT:{PORT} ...", flush=True)
    server.serve_forever()
