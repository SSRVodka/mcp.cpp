#include "mcp_streamable_http_client.h"

#include <algorithm>
#include <cctype>
#include <sstream>
#include <stdexcept>
#include <vector>

namespace mcp {
namespace {
std::string trim(std::string value) {
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front())))
        value.erase(value.begin());
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back())))
        value.pop_back();
    return value;
}
}

streamable_http_client::streamable_http_client(const std::string& endpoint,
                                               bool validate_certificates,
                                               const std::string& ca_cert_path)
    : endpoint_(endpoint) {
    const auto scheme_end = endpoint.find("://");
    if (scheme_end == std::string::npos)
        throw std::invalid_argument("MCP HTTP endpoint must include a scheme");
    const auto path_start = endpoint.find('/', scheme_end + 3);
    base_url_ = path_start == std::string::npos ? endpoint : endpoint.substr(0, path_start);
    endpoint_ = path_start == std::string::npos ? "/" : endpoint.substr(path_start);
    http_client_ = std::make_unique<httplib::Client>(base_url_.c_str());
    set_timeout(timeout_seconds_);
#ifdef MCP_SSL
    http_client_->enable_server_certificate_verification(validate_certificates);
    if (!ca_cert_path.empty())
        http_client_->set_ca_cert_path(ca_cert_path.c_str());
#else
    (void)validate_certificates;
    (void)ca_cert_path;
#endif
}

void streamable_http_client::set_timeout(int timeout_seconds) {
    std::lock_guard<std::mutex> lock(mutex_);
    timeout_seconds_ = timeout_seconds;
    http_client_->set_connection_timeout(timeout_seconds_, 0);
    http_client_->set_read_timeout(timeout_seconds_, 0);
    http_client_->set_write_timeout(timeout_seconds_, 0);
}

void streamable_http_client::set_header(const std::string& key, const std::string& value) {
    std::lock_guard<std::mutex> lock(mutex_);
    default_headers_[key] = value;
}

void streamable_http_client::set_auth_token(const std::string& token) {
    set_header("Authorization", "Bearer " + token);
}

void streamable_http_client::set_capabilities(const json& capabilities) {
    std::lock_guard<std::mutex> lock(mutex_);
    capabilities_ = capabilities;
}

bool streamable_http_client::initialize(const std::string& client_name,
                                        const std::string& client_version) {
    try {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            session_id_.clear();
            initialized_ = false;
        }
        const auto result = send_jsonrpc(request::create("initialize", {
            {"protocolVersion", MCP_VERSION},
            {"capabilities", capabilities_},
            {"clientInfo", {{"name", client_name}, {"version", client_version}}}
        }));
        server_capabilities_ = result.value("capabilities", json::object());
        send_notification("initialized");
        std::lock_guard<std::mutex> lock(mutex_);
        initialized_ = true;
        return true;
    } catch (const std::exception& e) {
        LOG_ERROR("Streamable HTTP initialization failed: ", e.what());
        std::lock_guard<std::mutex> lock(mutex_);
        initialized_ = false;
        session_id_.clear();
        return false;
    }
}

bool streamable_http_client::ping() {
    try {
        send_request("ping");
        return true;
    } catch (...) {
        return false;
    }
}

response streamable_http_client::send_request(const std::string& method, const json& params) {
    const auto req = request::create(method, params);
    response result;
    result.id = req.id;
    result.result = send_jsonrpc(req);
    return result;
}

void streamable_http_client::send_notification(const std::string& method, const json& params) {
    send_jsonrpc(request::create_notification(method, params));
}

json streamable_http_client::send_jsonrpc(const request& req) {
    std::lock_guard<std::mutex> lock(mutex_);
    httplib::Headers headers{
        {"Content-Type", "application/json"},
        {"Accept", "application/json, text/event-stream"},
        {"MCP-Protocol-Version", MCP_VERSION}
    };
    for (const auto& [key, value] : default_headers_)
        headers.emplace(key, value);
    if (!session_id_.empty())
        headers.emplace("Mcp-Session-Id", session_id_);

    const auto request_json = req.to_json();
    auto result = http_client_->Post(endpoint_, headers, request_json.dump(), "application/json");
    if (!result) {
        throw mcp_exception(error_code::internal_error,
                            "MCP HTTP request failed: " + httplib::to_string(result.error()));
    }
    if (!req.is_notification() && result->has_header("Mcp-Session-Id"))
        session_id_ = result->get_header_value("Mcp-Session-Id");

    if (req.is_notification()) {
        if (result->status != 202 && (result->status / 100) != 2)
            throw mcp_exception(error_code::internal_error,
                                "MCP notification failed with HTTP " + std::to_string(result->status));
        return json::object();
    }
    if (result->status == 404 && !session_id_.empty()) {
        session_id_.clear();
        initialized_ = false;
        throw mcp_exception(error_code::internal_error, "MCP session expired");
    }
    if ((result->status / 100) != 2)
        throw mcp_exception(error_code::internal_error,
                            "MCP HTTP request returned HTTP " + std::to_string(result->status));
    return parse_response(result->body, result->get_header_value("Content-Type"), req.id);
}

json streamable_http_client::parse_response(const std::string& body,
                                            const std::string& content_type,
                                            const json& request_id) const {
    if (body.empty())
        return json::object();
    json message;
    if (content_type.find("text/event-stream") != std::string::npos) {
        const auto data = sse_message(body, request_id);
        if (data.empty())
            throw mcp_exception(error_code::internal_error, "MCP SSE response contained no JSON-RPC result");
        message = parse_peer_json(data);
    } else {
        message = parse_peer_json(body);
    }
    if (message.contains("error")) {
        const auto& error = message["error"];
        throw mcp_exception(static_cast<error_code>(error.value("code", -32603)),
                            error.value("message", "MCP request failed"));
    }
    return message.value("result", json::object());
}

std::string streamable_http_client::sse_message(const std::string& body, const json& request_id) {
    std::istringstream input(body);
    std::string line;
    std::string data;
    while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.rfind("data:", 0) != 0)
            continue;
        auto payload = trim(line.substr(5));
        if (payload.empty())
            continue;
        try {
            const auto message = parse_peer_json(payload);
            if (message.contains("id") && message["id"] == request_id)
                return payload;
        } catch (...) {
        }
    }
    return {};
}

json streamable_http_client::get_server_capabilities() { return server_capabilities_; }
json streamable_http_client::get_capabilities() { return capabilities_; }
bool streamable_http_client::is_running() const { return true; }

json streamable_http_client::call_tool(const std::string& tool_name, const json& arguments) {
    return send_request("tools/call", {{"name", tool_name}, {"arguments", arguments}}).result;
}

std::vector<tool> streamable_http_client::get_tools() {
    const auto response = send_request("tools/list").result;
    const auto list = response.value("tools", json::array());
    std::vector<tool> result;
    for (const auto& item : list) {
        tool current;
        current.name = item.value("name", "");
        current.description = item.value("description", "");
        current.parameters_schema = item.value("inputSchema", json::object());
        current.annotations = item.value("annotations", json());
        result.push_back(std::move(current));
    }
    return result;
}

json streamable_http_client::list_resources(const std::string& cursor) {
    json params = json::object();
    if (!cursor.empty()) params["cursor"] = cursor;
    return send_request("resources/list", params).result;
}
json streamable_http_client::read_resource(const std::string& uri) {
    return send_request("resources/read", {{"uri", uri}}).result;
}
json streamable_http_client::subscribe_to_resource(const std::string& uri) {
    return send_request("resources/subscribe", {{"uri", uri}}).result;
}
json streamable_http_client::list_resource_templates() {
    return send_request("resources/templates/list").result;
}

} // namespace mcp
