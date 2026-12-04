<!-- source-hash: d63e469254c9 -->
# 安全策略

[English](SECURITY.md)

## 支持的版本

| 版本 | 是否支持 |
|:--|:--|
| 1.x，自 1.0.0 起 | 是：安全修复进入最新的 1.x 版本 |
| 1.0.0 的 beta 与候选版本 | 否：请升级到 1.0.0 |
| 0.x | 否 |

## 报告漏洞

请通过 GitHub 私下报告漏洞：打开仓库的 [Security 页面](https://github.com/TabNahida/PACE/security)并选择
**Report a vulnerability**，或直接[新建安全公告](https://github.com/TabNahida/PACE/security/advisories/new)。在漏洞修复之前，
请不要为它开公开的 issue、拉取请求或讨论。

请尽量提供：

- 受影响的模块（TLS、QUIC、HTTP/1、HTTP/2、HTTP/3、WebSocket、DNS、代理、网关、运行时）以及 PACE 版本或提交；
- 构建配置：平台、编译器、密码学提供者（OpenSSL 或 AWS-LC）和 xmake 选项；
- 攻击者需要什么条件（网络位置、恶意对端、本地配置）以及能得到什么；
- 复现方式：测试、模糊测试输入、抓包，或能说明问题的最小程序；
- 如有修复建议，也请一并提供。

## 处理预期

PACE 由一个小团队维护。我们会尽快确认收到报告，与你商定严重程度和修复方案，并在修复发布之前保持沟通。我们无法承诺固定的响应或
修复时限。

## 披露

我们倾向于协调披露：先发布修复，再以 GitHub 安全公告说明问题、受影响的版本和修复版本，适用时附带 CVE。希望署名的报告者会在公告中
致谢。如果修复耗时较长，我们会与你商定披露日期。

## 范围

范围之内：本仓库中的库代码（`include/`、`src/`、`modules/`）及其构建文件，包括让普通配置变得不安全的默认值。
[安全模型](docs/explanation/security.zh.md)说明了 PACE 防御什么、把什么留给应用。

范围之外：

- OpenSSL、AWS-LC 或压缩库等依赖中的漏洞，请向上游报告（若 PACE 对它们的使用受到影响，也请告知我们）；
- 需要应用关闭某项防护才会出现的问题，例如 `insecure_skip_verify` 或 `allow_open_relay`；
- 仍在 PACE 文档所述限制之内的流量型拒绝服务；
- 示例、基准测试和测试代码，除非问题同样影响库本身。
