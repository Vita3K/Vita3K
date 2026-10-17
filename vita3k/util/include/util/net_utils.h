#pragma once

#include <http/state.h>
#include <util/log.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <regex>
#include <string>
#include <string_view>
#include <vector>

namespace net_utils {

enum class InterfaceType {
    Ethernet,
    Wifi,
    Other,
};

enum SceHttpMethods {
    SCE_HTTP_METHOD_GET,
    SCE_HTTP_METHOD_POST,
    SCE_HTTP_METHOD_HEAD,
    SCE_HTTP_METHOD_OPTIONS,
    SCE_HTTP_METHOD_PUT,
    SCE_HTTP_METHOD_DELETE,
    SCE_HTTP_METHOD_TRACE,
    SCE_HTTP_METHOD_CONNECT,
};

// https://username:password@lttstore.com:727/wysi/cookie.php?pog=gers#extremeexploit
struct parsedUrl {
    std::string scheme; // https
    std::string username; // username
    std::string password; // password
    std::string hostname; // lttstore.com
    std::string port; // 727
    std::string path; // /wysi/cookie.php
    std::string query; // ?pog=gers
    std::string fragment; // #extremeexploit
    bool invalid = false;
};

struct AssignedAddr {
    std::string name; // Name of the interface
    std::string addr; // Assigned address
    std::string netMask; // Network mask
    std::string gateway;
    std::array<std::string, 2> dns_servers{};
    bool link_up = false;
    InterfaceType type = InterfaceType::Other;
    std::array<uint8_t, 6> hardware_address{};
    bool has_hardware_address = false;
    std::string adapter_id;
    uint32_t interface_index = 0;
};

struct ProgressState {
    std::condition_variable cv;
    std::mutex mutex;
    bool canceled = false;
    bool pause = false;
};

struct ProgressData {
    uint64_t time;
    uint64_t bytes_already_downloaded;
};

using ProgressCallback = std::function<ProgressState *(float, uint64_t, uint64_t)>;

struct WebResponse {
    int curl_res = 0;
    std::string body;
    long http_code = 0; // Zero when no HTTP response was received.

    bool is_success() const {
        return curl_res == 0 && http_code / 100 == 2;
    }
};

struct CurlSession {
    void *handle = nullptr;
    void *headers = nullptr;
    bool is_keep_alive = false;
};

// Encode one form field or query parameter value, not a complete URL or form body.
std::string url_encode(const std::string &value);

bool download_file(const std::string &url, const std::string &output_file_path, const ProgressCallback &progress_callback = {});
WebResponse download_file_ex(const std::string &url, const std::string &output_file_path, const ProgressCallback &progress_callback = {}, const std::string &token = {}, CurlSession *session = nullptr);
std::string get_web_response(const std::string &url);
WebResponse get_web_response_ex(const std::string &url, const std::string &token = {}, const std::string &post_data = {}, CurlSession *session = nullptr, const std::atomic<bool> *cancel_flag = nullptr);
std::string get_web_regex_result(const std::string &url, const std::regex &regex);
WebResponse upload_file(const std::string &url, const std::string &input_file_path, const std::string &token, const std::string &metadata = {}, const ProgressCallback &progress_callback = {}, CurlSession *session = nullptr);
WebResponse upload_data(const std::string &url, const std::vector<unsigned char> &data, const std::string &filename, const std::string &token, CurlSession *session = nullptr);

CurlSession init_curl_download_session(const std::string &token, bool is_keep_alive = true);
CurlSession init_curl_upload_session(const std::string &token, bool is_keep_alive = true);
void cleanup_curl_session(CurlSession &session);

SceHttpErrorCode parse_url(const std::string &url, parsedUrl &out);
const char *int_method_to_char(const int n);
int char_method_to_int(const char *srcUrl);
std::string constructHeaders(const HeadersMapType &headers);
bool parseStatusLine(const std::string &line, std::string &httpVer, int &statusCode, std::string &reason);
bool parseHeaders(std::string &headersRaw, HeadersMapType &headersOut);
bool parseResponse(const std::string &response, SceRequestResponse &reqres);

bool socketSetBlocking(int sockfd, bool blocking);

std::vector<AssignedAddr> get_all_assigned_addrs();
std::optional<std::array<uint8_t, 6>> get_interface_hardware_address(std::string_view interface_name);
inline constexpr int32_t NO_NETWORK_INTERFACE = -1;
bool is_same_host_interface(const AssignedAddr &left, const AssignedAddr &right);
std::vector<AssignedAddr> get_assigned_addrs_by_type(const std::vector<AssignedAddr> &addresses, InterfaceType type);
AssignedAddr get_selected_assigned_addr(int32_t &outIndex);
std::optional<AssignedAddr> get_selected_assigned_addr(int32_t &outIndex, InterfaceType type);
std::optional<std::string> get_connected_wifi_ssid(const AssignedAddr &address);
std::optional<std::string> get_virtual_wifi_ssid(const AssignedAddr &address);
std::optional<AssignedAddr> select_internet_host_address(const std::vector<AssignedAddr> &addresses,
    int32_t &ethernet_index, int32_t &wifi_index, bool ethernet_mode, bool pstv_mode = true,
    int32_t dolce_index = NO_NETWORK_INTERFACE);
std::array<std::optional<AssignedAddr>, 2> get_guest_interface_addresses(const std::vector<AssignedAddr> &addresses,
    int32_t &ethernet_index, int32_t &wifi_index, bool pstv_mode, int32_t dolce_index = NO_NETWORK_INTERFACE);
void init_address(int32_t &outIndex, uint32_t &netAddr, uint32_t &broadcastAddr, uint32_t &netMask);

} // namespace net_utils
