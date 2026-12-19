/**
 * @file mcp_streamable_http_client.h
 * @brief MCP Streamable HTTP client.
 */
#ifndef MCP_STREAMABLE_HTTP_CLIENT_H
#define MCP_STREAMABLE_HTTP_CLIENT_H

#include "mcp_client.h"
#include "../common/httplib.h"

#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace mcp {

class streamable_http_client : public client {
public:
    explicit streamable_http_client(const std::string& endpoint,
                                    bool validate_certificates = true,
                                    const std::string& ca_cert_path = "");
    ~streamable_http_client() override = default;

    bool initialize(const std::string& client_name, const std::string& client_version) override;
    bool ping() override;
    void set_capabilities(const json& capabilities) override;
    response send_request(const std::string& method, const json& params = json::object()) override;
    void send_notification(const std::string& method, const json& params = json::object()) override;
    json get_server_capabilities() override;
    json call_tool(const std::string& tool_name, const json& arguments = json::object()) override;
    std::vector<tool> get_tools() override;
    json get_capabilities() override;
    json list_resources(const std::string& cursor = "") override;
    json read_resource(const std::string& resource_uri) override;
    json subscribe_to_resource(const std::string& resource_uri) override;
    json list_resource_templates() override;
    bool is_running() const override;

    void set_auth_token(const std::string& token);
    void set_header(const std::string& key, const std::string& value);
    void set_timeout(int timeout_seconds);

private:
    json send_jsonrpc(const request& req);
    json parse_response(const std::string& body, const std::string& content_type,
                        const json& request_id) const;
    static std::string sse_message(const std::string& body, const json& request_id);

    std::string endpoint_;
    std::string base_url_;
    std::unique_ptr<httplib::Client> http_client_;
    std::map<std::string, std::string> default_headers_;
    json capabilities_ = json::object();
    json server_capabilities_ = json::object();
    std::string session_id_;
    mutable std::mutex mutex_;
    int timeout_seconds_ = 30;
    bool initialized_ = false;
};

} // namespace mcp

#endif
