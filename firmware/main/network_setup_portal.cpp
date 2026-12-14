#include "network_setup_portal.hpp"

#include <array>
#include <cstdio>
#include <cstring>
#include <memory>
#include "cJSON.h"
#include "esp_random.h"
#include "lwip/sockets.h"

namespace attendance {
namespace {
constexpr auto page = R"HTML(<!doctype html><html lang="zh-CN"><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>考勤终端设置</title>
<style>body{max-width:32rem;margin:2rem auto;padding:0 1rem;font:1rem system-ui;background:#f3f7f4;color:#153c2c}form{background:white;padding:1rem;margin:1rem 0;border-radius:12px}label{display:block;margin:.6rem 0}input,button{font:inherit;padding:.5rem}input{width:95%}button{background:#17624a;color:white;border:0;border-radius:6px}</style>
<h1>考勤终端设置</h1>
<form id="wifi"><h2>连接现场 Wi-Fi</h2><label>2.4 GHz 网络名<input name="ssid" required maxlength="32"></label><label>Wi-Fi 密码<input name="password" type="password" maxlength="64"></label><button>试连并保存</button></form>
<form id="bind"><h2>绑定考勤后台</h2><label>服务地址<input name="server" required maxlength="192" placeholder="https://example.org/attendance"></label><label>设备编号<input name="device" required maxlength="64"></label><label>一次性绑定码<input name="code" type="password" required maxlength="128"></label><button>绑定并重启</button></form>
<p id="status" role="status">正在读取状态</p>
<p>切换 Wi-Fi 时热点可能短暂断开，请重新连接后查看结果。绑定成功后终端会重启。</p>
<script>
const statusLine = document.getElementById('status');
let submitting = false;
const labels = {ready:'等待操作',queued:'已提交',testing:'正在试连',saved:'Wi-Fi 已保存，可以绑定',online:'Wi-Fi 已连接，可以绑定',connection_failed:'连接失败，请检查 Wi-Fi',storage_error:'保存失败',cancelled:'操作已取消',offline:'请先连接现场 Wi-Fi',activated:'绑定成功，终端即将重启',invalid_or_expired_code:'绑定码无效，请重新生成',no_reply:'服务无响应，请核对地址和网络',invalid_input:'输入有误，请核对地址、设备编号和绑定码',busy:'已有操作正在进行'};
labels.pending_events = '仍有待上传记录。请先在原后台同步，再更换服务器或设备编号。';
const show = value => statusLine.textContent = labels[value] || value;
for (const form of document.forms) form.onsubmit = async event => {
  event.preventDefault();
  if (submitting) return;
  submitting = true;
  try {
    const response = await fetch('/' + form.id, {method:'POST', headers:{'Content-Type':'application/json','X-Setup-Token':'@TOKEN@'}, body:JSON.stringify(Object.fromEntries(new FormData(form)))});
    show(await response.text());
    if (response.ok) form.querySelector('input[type=password]').value = '';
  } catch { show('热点连接中断，请重新连接。'); }
  finally { submitting = false; }
};
setInterval(async () => {
  if (submitting) return;
  try { const response = await fetch('/status'); if (response.ok) show(await response.text()); } catch {}
}, 2000);
</script></html>)HTML";

bool from_setup_interface(httpd_req_t *request)
{
    sockaddr_storage address{};
    socklen_t size = sizeof(address);
    if (getsockname(httpd_req_to_sockfd(request), reinterpret_cast<sockaddr *>(&address), &size) != 0) {
        return false;
    }
    const auto setup_ip = inet_addr("192.168.4.1");
    if (address.ss_family == AF_INET && size >= sizeof(sockaddr_in)) {
        return reinterpret_cast<const sockaddr_in *>(&address)->sin_addr.s_addr == setup_ip;
    }
#if CONFIG_LWIP_IPV6
    if (address.ss_family == AF_INET6 && size >= sizeof(sockaddr_in6)) {
        // A dual-stack HTTP listener represents IPv4 connections as mapped IPv6 addresses.
        const auto &ip = reinterpret_cast<const sockaddr_in6 *>(&address)->sin6_addr;
        return IN6_IS_ADDR_V4MAPPED(&ip)
            && std::memcmp(ip.s6_addr + 12, &setup_ip, sizeof(setup_ip)) == 0;
    }
#endif
    return false;
}

template <std::size_t N>
bool copy_field(const cJSON *json, const char *key, char (&output)[N])
{
    const auto *field = cJSON_GetObjectItemCaseSensitive(json, key);
    if (!cJSON_IsString(field) || std::strlen(field->valuestring) >= N) return false;
    std::strcpy(output, field->valuestring);
    return true;
}
} // namespace

bool NetworkSetupPortal::start()
{
    if (server_) return true;
    if (!queue_) queue_ = xQueueCreate(1, sizeof(SetupRequest));
    if (!queue_) return false;
    std::array<unsigned char, 16> bytes{};
    esp_fill_random(bytes.data(), bytes.size());
    std::array<char, 33> encoded{};
    for (std::size_t i = 0; i < bytes.size(); ++i) std::snprintf(encoded.data() + i * 2, 3, "%02x", bytes[i]);
    nonce_ = encoded.data();
    report("ready");
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_open_sockets = 3;
    config.lru_purge_enable = true;
    config.recv_wait_timeout = 2;
    if (httpd_start(&server_, &config) != ESP_OK) return false;
    for (const auto *uri : {"/", "/status", "/wifi", "/bind"}) {
        httpd_uri_t route{};
        route.uri = uri;
        route.method = (std::strcmp(uri, "/wifi") == 0 || std::strcmp(uri, "/bind") == 0) ? HTTP_POST : HTTP_GET;
        route.handler = serve;
        route.user_ctx = this;
        if (httpd_register_uri_handler(server_, &route) != ESP_OK) {
            stop();
            return false;
        }
    }
    return true;
}

void NetworkSetupPortal::stop()
{
    if (server_) httpd_stop(server_);
    server_ = nullptr;
    SetupRequest discarded{};
    if (queue_) xQueueReceive(queue_, &discarded, 0);
}

bool NetworkSetupPortal::take(SetupRequest &request)
{
    return server_ && xQueueReceive(queue_, &request, 0) == pdTRUE;
}

esp_err_t NetworkSetupPortal::serve(httpd_req_t *request)
{
    auto &portal = *static_cast<NetworkSetupPortal *>(request->user_ctx);
    if (!from_setup_interface(request)) return httpd_resp_send_err(request, HTTPD_403_FORBIDDEN, "setup hotspot only");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    httpd_resp_set_type(request, "text/plain; charset=utf-8");
    if (request->method == HTTP_GET) {
        if (std::strcmp(request->uri, "/status") == 0) return httpd_resp_sendstr(request, portal.status_.load());
        std::string html = page;
        html.replace(html.find("@TOKEN@"), 7, portal.nonce_);
        httpd_resp_set_type(request, "text/html; charset=utf-8");
        return httpd_resp_sendstr(request, html.c_str());
    }
    char token[33]{};
    if (httpd_req_get_hdr_value_str(request, "X-Setup-Token", token, sizeof(token)) != ESP_OK || portal.nonce_ != token) {
        return httpd_resp_send_err(request, HTTPD_403_FORBIDDEN, "invalid setup session");
    }
    if (request->content_len == 0 || request->content_len > 1024) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "invalid_input");
    }
    std::string body(request->content_len, '\0');
    for (std::size_t offset = 0; offset < body.size();) {
        const int count = httpd_req_recv(request, body.data() + offset, body.size() - offset);
        if (count <= 0) return ESP_FAIL;
        offset += count;
    }
    const std::unique_ptr<cJSON, decltype(&cJSON_Delete)> json(cJSON_ParseWithOpts(body.c_str(), nullptr, true), cJSON_Delete);
    SetupRequest input{};
    input.bind = std::strcmp(request->uri, "/bind") == 0;
    if (!cJSON_IsObject(json.get()) || !(input.bind
            ? copy_field(json.get(), "server", input.first) && copy_field(json.get(), "device", input.second)
                && copy_field(json.get(), "code", input.third)
            : copy_field(json.get(), "ssid", input.first) && copy_field(json.get(), "password", input.second))) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "invalid_input");
    }
    if (xQueueSend(portal.queue_, &input, 0) != pdTRUE) {
        httpd_resp_set_status(request, "409 Conflict");
        return httpd_resp_sendstr(request, "busy");
    }
    return httpd_resp_sendstr(request, "queued");
}
} // namespace attendance
