# 智能体（Agent）

本文写智能体现行行为、接口与硬约束，给改智能体代码和做验收的人看。设计决策（D1–D13）仍是硬约定，见 §2；产品决定的日期、事故复盘与阶段交付时间见 [AGENT_HISTORY](../archive/AGENT_HISTORY.md)，安全边界细节另见 [SECURITY_BOUNDARIES](SECURITY_BOUNDARIES.md)，测试入口与超时见 [TESTING](../dev/TESTING.md)，性能数字见 [perf-notes](../dev/perf-notes/AGENT_STAGE4.md)。

## 1. 定位与边界

启动器内置的**实例维护与启动助手**：观察实例事实、解释异常、制定计划并执行受控修改，也支持按玩家的一句话启动已有实例，或安装并启动新实例。不做通用代码助手，不做无人值守维护，不执行模型生成的任意脚本。

- 能做的：锁定实例内读目录/读文本/写配置白名单；跑启动诊断与崩溃诊断；看日志结尾与崩溃报告；改启动器设置（白名单键）；启停、兼容分析与修复模组；搜索并安装模组/资源包/光影；安装、切换与回滚加载器；建/恢复维护备份；只读检查升级并按需打开现有向导；联网抓取/搜索；固定诊断命令；stdio MCP；列出与正式启动已有实例、搜索版本与整合包、新建实例（原版/加载器/整合包）并启动。
- 不做的：任意命令（`command.run`）、HTTP/SSE MCP、后台自动维护、跨用户数据。
- 不配置智能体也能正常用启动器其它功能；智能体故障不阻断启动。

## 2. 设计约定（不可随手改）

| ID | 约定 |
| --- | --- |
| D1 | 导航顺序 主页/管理/下载/设置/智能体，启动默认主页 |
| D2 | 会话是启动器级全局目录 `%LOCALAPPDATA%\WTFML\agent`，默认明文 JSON，与游戏文件夹解耦 |
| D3 | 原生 loop + 受控工具；skill 编译进程序，不从远程下载 |
| D4 | 只有一种会话（内部 id `general`），无模式切换。系统提示为 `core.md` + 9 个内置 skill 的索引；模型通过 `skill.load` 按需加载，确定场景由启动器自动附上。`command.diagnose` 仅在开启「允许诊断命令」时下发，`game.*` 仅在开启「游戏内提问」时下发 |
| D5 | 权限分三档（`Agent/PermissionMode`：`ask` 逐项确认 / `auto` 自动审批，默认 / `full` 完全访问），全局一份。底线 6 项（`saves/` 下的 `fs.write`、`instance.repairCore`、`settings.set` 改 `java.path` 或 `args.extraJvm`、`mcp__*`、`command.diagnose`、`backup.restore`）三档均逐次确认，计划批准不覆盖；其余写操作按当前档位或已批准计划的当前一步放行（工具名与整份参数都对得上才算）。实例内已脱敏的只读（配置、完整文件名清单、其他文本、完整实例清单）在自动审批与完全访问档自动读取。严格外发与权限档正交：开着时三档都逐次确认，并在输入框旁亮「严格外发已开」胶囊；卡挂着时切档或关掉严格外发会按新档位重算这张卡 |
| D6 | 只做 OpenAI-compatible 子集 + 枚举化适配，不接受任意 header/URL 模板/脚本 |
| D7 | MCP 只做 stdio，单独验收；首次启动/改配置/重连都确认；文件身份变了重新确认；不自动重连；工具逐次审批 |
| D8 | 实例维护类工具首次调用锁定实例，之后不跟主页切换，不接受模型传的实例 id；`play.*` 不锁实例（见 D13） |
| D9 | 只开放固定诊断命令 + 参数白名单，默认关闭；任意可执行文件未开放 |
| D10 | 删除会话不删备份；备份带来源实例与 `sourceSessionId`；智能体备份并入启动器备份（#129），在实例设置「备份与操作」页的「从快照恢复…」里与快照一起列出、可还原 |
| D11 | 外发按内容判定：自动读取脱敏日志/崩溃报告/实例与目录元数据；配置/完整文件名/完整实例清单在逐项确认档逐次确认、自动审批与完全访问档自动读取脱敏片段（`play.instances` 例外：只发 id、名称、游戏版本、加载器，自动）；凭据与二进制硬阻断 |
| D12 | 事务工作区自动授权（`AgentAutoSafe::Authorizer`）：权限档在「自动审批」或「完全访问」时自动生效，无独立开关。放行同一事务工作区里的修改与测试启动，以及 `repair.begin`、`backup.create`；不覆盖底线 6 项与外发确认；跨工作区写入回到逐次确认，`fs.write` 路径带 `..` 硬阻断；无时效与启动次数上限；验证失败自动回滚；换会话/换实例/关窗失效，事务结束不清授权只清事务绑定并写 `audit.json` |
| D13 | 启动与安装游戏工具（`play.*`）：所有会话都可用，不锁会话实例，宿主每次对照当前游戏目录现查。`play.launch` 三档自动；`play.searchModpacks` / `play.modpackVersions` 在「自动审批」和「完全访问」下自动；`play.install` 在「逐项确认」「自动审批」下确认一次即安装并在完成后正式启动，在「完全访问」下自动执行并产出带「删除此实例」按钮的「已自动执行」卡 |

## 3. 架构与依赖

`ui/Agent*` → `AgentController` → `src/agent/`（loop / context / session / provider / policy / tools）→ 现有网络与业务层。

- `ui/Agent*` 只 include `ui/` 与值类型，不 include `src/`。
- `src/agent/` 不 include `ui/` 或 `MainWindow`；业务能力只经宿主接口接入：`AgentLauncherHost`（诊断/设置/模组/备份）、`AgentLaunchHost`（测试启动）、`AgentRepairHost`（建工作区/提交回滚）、`AgentModHost`（平台查询/下载/核心修复），实现都在 `src/controllers/AgentLauncherHostImpl.*` 与 `AgentModPlatform.*`。
- 网络只走 `AgentModelClient`；凭据只走 `AgentSecretStore`；会话落盘只走 `AgentSessionStore`；路径只从 `AgentPaths` / `AppPaths` 取。
- UI 更新在主线程；网络异步；同一会话最多 1 个模型请求、1 个工具；异步工具有代次，取消后旧回调丢弃。

## 4. 界面

- 智能体页双栏：左侧会话栏（新建/搜索/分组/重命名/固定/删除），右侧聊天区。空白「新对话」在发出第一条消息前不进入历史列表，避免空会话带着旧的相对时间占一行；改过名、固定、加密或关联实例的除外。
- 顶行：标题、API 状态胶囊、实例胶囊、`⋯`（重命名/固定/加密存储/导出/删除）、API 设置。
- 输入岛始终显示。API 未配置时输入框只读、发送位换成「配置 API」主按钮（有无历史对话同一处），胶囊提示写具体原因。输入框底部工具条右侧放权限档下拉按钮，显示当前档名（逐项确认 / 自动审批 / 完全访问），点开是三项带说明行与勾选高亮的菜单，默认「自动审批」；不在 HUD 或设置页重复放选择器，也不弹首次说明。
- 权限档按钮右边是「思考：…」胶囊，同一套外观，点开是选档菜单，当前档打勾；当前模型不支持推理时整颗不显示。底栏放不下时先收起「Enter 发送 · Shift+Enter 换行」，两颗胶囊不压缩。输入岛上方一行工作流状态（阶段/计划步数/证据数），空串收起；当前处置关联崩溃时带前缀「崩溃急救 · 」。阶段显示中文名且整行只出现一次：工作流进行中用工作流那句（受阻时补「缺少能力」），否则用执行控制器那句。
- 计划审批卡里，执行时仍会单独弹卡的步骤行末尾标「执行时单独确认」；步骤写了 `rollback` 时在理由后显示「（回退：…）」，卡上写明可重试的失败（事务冲突、工作区登记失效、网络、超时）原地重发同一步不需要再次批准；「逐项确认」档下的平台查询首次确认卡写明「确认后，本会话内的平台查询不再询问。」
- 消息区：用户气泡、助手 Markdown、推理折叠、错误/中断、工具卡、审批卡（计划卡复用审批卡）与「已自动执行」卡。「完全访问」档每次自动执行写/安装操作后，在对应工具卡之后紧跟一张只读「已自动执行」卡（含操作摘要与「还原」「撤销安装」「删除此实例」等撤销按钮，重开会话按锚点插回原位）。思考过程两种折叠方式：「思考过程」那颗按钮，或直接点思考正文（拖选文字不算点击）；收起后按钮上写「思考过程（已折叠 · N 字）」，字数按渲染后的可见纯文本计算（去掉 Markdown 标记与换行，emoji 等代理对按 1 字计）。滚动跟随只在用户本来就贴着底部时生效：上翻阅读后，流式正文/工具卡/提示的更新不再把画面拽回最下方，折叠或展开思考过程同理；`Ctrl+End`（对话视图有焦点时）或滚轮回到最底部恢复跟随。
- **联网卡**：一轮（两条玩家消息之间）里的联网调用合成一张卡，摆在第一次联网的位置。进行中写「正在搜索「…」」「正在读取 mcmod.cn」，停在审批上写「等待确认」；做完收成一句「搜索 3 次，读取 6 个网页」，次数按搜索词数，网页按读到的不同网址数。展开后按先后列出搜索词与网页（站点 · 标题），没读到的写明原因。卡由会话消息现算（`src/controllers/AgentWebCard.cpp`），进行中与重开会话是同一份算法。
- **链接**：回答与联网卡里的链接用默认浏览器打开，只认 http/https；模型直接写出来的裸网址也可点（`AgentMarkdown`）。
- API 设置页「联网」组一行「搜索服务」：右侧按顺序写已启用的服务名，点进「搜索服务」页（`AgentWebSearchPage`，嵌在设置页里当第二层，返回时设置页没保存的改动还在）。可同时启用多家、用上移下移排顺序；点一行就地展开，填密钥（SearXNG 填地址）、打开「申请密钥」链接或清除已存密钥。改动当场生效，没有「保存」：密钥和地址在回车或焦点离开时存，密钥不回显。必须有密钥或地址的服务没填时点开关只展开，存好后自动启用，排到第一家不带密钥的之前；清掉它的密钥或地址则移出「已启用」。名称下写配置状态（Exa、Parallel 没存密钥时写「密钥可选」）；最近一次失败时改写原因：密钥无效、额度已用尽或请求过于频繁、连接失败。
- API 设置页的「诊断」组放允许诊断命令（默认关）与记住修复病例，底栏有「MCP 服务器…」入口。
- 附件（#389）：粘贴剪贴板图片、拖入本地图片文件、点输入框底栏的「添加图片」按钮（多选）都能往输入框里放附件；粘贴达到 2000 字符的文本自动转成文本附件（`pasted-text-N.txt`），输入框里不再堆字。多张图片的剪贴板在 Windows 上给的是 HTML：`<img src>` 里的 `data:` 内嵌图直接解码成附件，多张时名字带序号；本地临时文件只收路径，交给控制器读盘。读得到图时这次粘贴只留附件，文本不插进输入框。网页上的远程图读不到，提示条写明原因；一张都读不到时文本照旧按长文本 / 普通粘贴处理。只带空白的文本不插进输入框。附件摆在输入框上方的附件条里（56×56 圆角缩略图，文本附件用文件图标卡），右上角可删，悬停提示写名称与尺寸。拖到输入框上时底边画 1 px 虚线。
- 用户协议：正文显示在「设置 → 关于 → 用户协议」，智能体发送前不弹协议、不记同意版本。协议对智能体约定的要点见 §5.7。
- HUD 是智能体的第二个入口，直接跟随智能体页当前打开的会话（不另起独立会话），只显示文字回复、一行工具状态（联网时写出在搜什么、在读哪个站）、确认卡、完全访问自动执行一行提示与进度条；回合在跑时在 HUD 与完整界面或各页签间切换不打断执行。未配置 API 时 HUD 输入框按本地实例搜索并选中当前实例（启动仍点 ▷），不进入智能体流程。见 [HUD](HUD.md)。
- 主题、尺寸、无障碍沿用现有 Theme 令牌与 `objectName`。

## 5. API 与网络安全

### 5.1 Provider 与模型

设置页先选**厂商**（内置目录 `ui/AgentProviderCatalog`：OpenAI、DeepSeek、通义千问、Kimi、智谱、SiliconFlow、OpenRouter、Ollama、LM Studio、自定义），选完自动填接口地址与认证方式。接口地址合法、且有密钥（填了或存过）或主机是本机或局域网地址时，停手 600ms 后自动 `GET /models`（`AgentModelClient::listModels()`）；打开已配好的设置页、换厂商（哪怕地址没变）、改地址 / 密钥 / 认证方式都会重拉一次，「重新获取」手动再拉。拉到的模型进一颗不可编辑的下拉，是选模型的主方式，「手动填写」换成输入框，给不提供列表的服务用。

已保存的密钥只用于**同一个接口地址**：换了厂商或改了地址又没填新密钥时，不拿旧密钥去撞 401，改为在下拉下面写明「已保存的密钥属于另一个接口地址；填写这一家的 API Key 后会自动获取最新模型列表。」；本机网关与「不认证」模式照拉不误（不带认证头）。云端地址没密钥时写明「尚未填写 API Key，先显示内置清单」。

列表按服务端给的形状读：`data` / `models` / `items` 数组或顶层数组，条目的 `id`（退而求其次 `model`），上限 `context_window` 或 `context_length`，输出上限 `max_output_tokens` 或 `max_completion_tokens`，显示名 `name` / `display_name`。分页的网关跟 `links.next`（或 `has_more` + 游标）把页翻完，最多 20 页 / 5000 个；跨主机的下一页链接不跟，没能列全时在说明里如实写「接口还有更多，未能全部列出」。当前选中的模型如果接口没列出来，仍补进下拉，不会因为一次刷新而消失。失败时按错误显示原因（如「接口返回 401：密钥无效或未填写。」），并回落到目录里的内置清单。选中模型后按模型能力顶满上下文上限与输出上限：上下文窗口优先采用 `GET /models` 声明的 `context_window`，其次采用内置清单。接口声明有效的上下文窗口和 `max_output_tokens` 时优先采用接口输出上限，其次采用能放进所选窗口的内置输出上限，再回落到默认 4096 token。默认输出最多为窗口减 1。接口只接收 1024～1000 万 token 的窗口和 1～100 万 token 的输出声明，输出必须小于窗口。窗口未知时保留当前输入值。打开设置页后，接口元数据到达时刷新模型说明。手动编辑的值会保留，换模型后重新应用该模型的上限。

图片输入能力（`imageInput`：auto / yes / no）：用户声明最高优先；`auto` 只认接口给的结论——`GET /models` 里模型自己声明的（`input_modalities`、`architecture.input_modalities` / `architecture.modality`、`capabilities.vision`、`supports_vision` 等字段），或向 `POST /chat/completions` 发一条只带一张 2×2 像素 PNG 的最小请求实测（`AgentModelClient::probeImageSupport()`）。内置目录里的 `supportsImages` 只是界面提示，**不参与拦截**（它会过期：`deepseek-flash` 曾被旧标记拦下）。设置页里换了模型会去实测一次并把结论写在「图片输入」下面；发送图片前若还没有结论，先实测再走预检：实测说不收就拦下并弹窗，说支持才发；没测出结论（认证失败、限流、网络错误、端点没明说原因）同样拦下，写清原因并提示可以改设「支持」。带图片的请求真发出去被端点按「不收图片」拒掉时，记住这个模型不收图片并把错误改成一眼能看懂的那句。结论按「接口地址 | 模型 | 认证方式」记在内存里，换模型或换地址就重新测。

本机与局域网 / 云端不由用户设置：主机是回环地址、私有或 CGNAT IP 段（10/8、172.16/12、192.168/16、100.64/10、fc00::/7）、链路本地（169.254/16、fe80::/10），或单段主机名及 `.local` / `.lan` / `.home.arpa` / `.internal` / `.ts.net` 域名时，均按本机或局域网服务处理，允许 http:// 与「不认证」模式；公网地址必须 https://（`AgentProviderAdapters::validateBaseUrl()`）。保存时控制器按地址推断写入配置的 `deployment` 与 `localHttpAllowed`，旧配置无需迁移。

厂商目录只是界面侧的默认值，不参与策略判定：URL 仍过 `AgentProviderAdapters::validateBaseUrl()`，密钥仍只走 `AgentSecretStore`。订阅制/plan 类入口（OAuth）暂不支持。手调参数（上下文长度、单次最多输出、温度、等待超时、协议适配）收在设置页「高级」里，默认收起。

思考强度在输入框底栏的「思考」胶囊里选（`off / low / medium / high`，写进 `profile.reasoningEffort`），胶囊只在目录标了 `supportsReasoning` 的模型上出现；发送时映射成 `reasoning_effort`，`off` 或不支持时整条不发。对话请求与收尾轮按配置带上；摘要压缩请求不发（交接摘要只是机械转写）。

### 5.2 Provider 兼容子集

`POST <base>/chat/completions`；支持 `messages`、`tools`、`tool_choice:auto`、流式 SSE 与非流式 JSON；解析 `delta.content`、`reasoning_content`、`tool_calls`、`finish_reason`、`usage`、`data: [DONE]`。适配项只允许枚举：

| 适配项 | 取值 | 默认 |
| --- | --- | --- |
| `authMode` | bearer / api-key-header / none | bearer |
| `stream` | on / off | on |
| `maxTokensField` | max_tokens / max_completion_tokens | max_tokens |
| `systemRole` | system / developer | system |
| `reasoningEcho` | display-only / send-back | display-only |
| `sendTemperature` | on / off | on |
| `sendToolChoice` | on / off | on |

工具线上名必须匹配 `^[A-Za-z0-9_-]+$`；内部 `fs.read` 映射为 `fs_read`。`send-back` 只回传最后一条用户消息之后（当前工具循环）那些 assistant 的 `reasoning_content`，历史轮的推理不再发回去；`display-only` 下只有推理、没有正文也没有调用的 assistant 整条不发。错误分类：`NoConfiguration / Unauthorized / RateLimited / Quota / Network / Protocol / ContextOverflow / ToolError / EgressApprovalRequired / EgressBlocked / ApprovalDenied / Cancelled / Internal`；401/403/配额不重试，首字节前网络/429/5xx 最多 2 次（1 s / 4 s，尊重 `Retry-After` 头给的秒数或 HTTP 日期），流开始后失败保留部分文本不自动重发。`"error": null` 与空串不算错误；HTTP 200 的 JSON 错误体与 SSE 里的 `error` 对象按错误体文本分类（额度 / 上下文超长 / 限流可重试 / 其余协议错误），不再一律报「空响应」或不可重试的协议错误。带 `stream_options` 的 400/422 去掉用量选项重试一次，错误体已明说输入超长时不重试。

### 5.3 凭据

模型密钥由 Windows 凭据管理器保存，凭据名使用配置 ID 与规范化接口地址的 SHA-256。主机名忽略大小写，路径区分大小写，默认端口和末尾斜杠按同一地址处理。旧密钥只迁移到已保存的接口地址。切换地址清空输入框，并重置图片外发确认。主路径失败用 DPAPI 后备，两条都失败拒绝保存并保留旧值。密钥不回显，不进日志、会话、错误、导出或 URL。

### 5.4 网络边界

接口地址只接受 `https://`；本机回环、私有/CGNAT IP 段（10/8、172.16/12、192.168/16、100.64/10、fc00::/7）、链路本地（169.254/16、fe80::/10）以及单段主机名或 `.local` / `.lan` / `.home.arpa` / `.internal` / `.ts.net` 域名也可用 `http://`，按地址自动判定，无需勾选；拒绝 userinfo、片段、查询参数。不跟随重定向、不忽略 TLS 错误；响应 16 MB、SSE 单行 1 MB。对话请求、模型列表与连接测试都带 `User-Agent: WTFML-Agent/1`（与网页抓取同一个标识）：有的服务方前置 Cloudflare 按 UA 拦截，不能依赖 Qt 的默认值。

### 5.6 模型上下文的数据外发范围（D11）

#### 5.6.2 默认边界

| 数据类型 | 默认行为 |
| --- | --- |
| 脱敏日志、崩溃报告、锁定实例元数据、必要目录元数据、实例总数 | 自动读取；界面不另弹提示（用的哪家模型服务，玩家配置时就知道了） |
| 配置、完整文件名清单、其他文本、完整实例清单 | 逐项确认档逐次确认；自动审批与完全访问档自动读取脱敏片段；没有会话级目录放行 |
| 凭据文件/凭据存储、二进制 | 硬阻断 |
| 附件（用户显式附加的图片与文本） | 本地部署直接放行；云端首次发图片要确认一次，确认后写进配置不再问；严格模式逐次确认。文件名像凭据文件、或路径在启动器数据目录里的硬阻断。图片一律重编码后发出，文本附件与输入框里打的字走同一套脱敏。图片能不能发只看接口给的结论（模型列表声明或实测，见 §5.1），不按内置目录的标记拦 |
| 严格模式 | 三档都逐次确认（含自动审批 / 完全访问档）；硬阻断不变 |

#### 5.6.2.1 当前脱敏方案

`AgentRedaction` 以内容为主、文件名为辅：键名按 `_`、`-`、`.` 与驼峰切词根，命中 `password/passwd/pwd/secret/token/credential(s)/cookie/csrf/session/apikey` 或相邻 `api/key`、`private/key`、`access/key` 时把值换成 `<redacted>`；值少于 6 字符不遮；固定形态覆盖 `Authorization: Bearer …`、`Bearer …`、`sk-…`、JWT、`AKIA…`、PEM 私钥块。凭据文件名按 dotenv 家族、证书后缀、`credential/secret/token/apikey` 词根判定。日志与崩溃报告里的本机绝对路径换成 `<path>`；诊断结果经字段白名单投影，不带 Java 路径、数据根、原始 stack trace。

限制：词根表之外的自造字段名靠固定令牌形态兜底；裸 Windows 用户名、启动参数回显与硬件指纹仍可能出现在日志片段里。

### 5.7 用户协议

- 正文与显示位置：正文在 `assets/legal/user-agreement.zh-CN.txt` 与 `user-agreement.en.txt`（运行时资源），代码读 `:/legal/user-agreement.…`（`src/util/UserAgreement.cpp`），按界面语言取那一份。`LauncherPreferencesController` 读出后交给 `MainWindowUI::setAboutUserAgreement()`，显示在「设置 → 关于 → 用户协议」；资源读不到时那一节不显示。
- 只在「设置 → 关于」：智能体发送前不弹协议、不记同意版本，发送路径不读协议。
- 结构：正文八条——协议范围、程序性质、账号与数据、内容规范、内容审核、第三方服务、知识产权、再分发。
- 定位：本程序是本地客户端，不提供生成式人工智能服务，不托管模型。模型服务、接口地址、密钥、费用全部由用户自行准备。
- 隐私：不上传用户的个人信息与使用数据，不向项目组服务器发任何用户信息；只向相应服务发完成请求所必需的数据；设置、令牌、密钥与会话记录的落点和加密方式逐项写明。
- 禁止内容：用户不得通过本程序发送、上传或促使模型生成违法与不良信息，正文一句写完，不逐项列举。
- 无审核：本程序不扫描、不拦截、不保存用户发给模型的内容；本地保存的是用户自己的会话记录，用于继续对话与导出。
- 第三方处理：用户发送的内容由用户所选的模型服务商处理，适用该服务商的条款与隐私政策。
- 不重复许可：第七条一只指路「设置 → 关于 → 运行环境与许可」里的 GNU GPL v3，不重述许可授予、担保与责任限制，并写明本协议不另作限制。
- 再分发：第三方二次分发、修改后分发或捆绑分发本程序所引发的法律责任由实施分发的第三方承担，项目组不对第三方分发版本的完整性、安全性及后果负责。

## 6. 会话、上下文与存储

### 6.1 存储位置

`%LOCALAPPDATA%\WTFML\agent`，与游戏文件夹解耦；缓存与断点续传在 `%LOCALAPPDATA%\WTFML\cache`。测试用 `QCoreApplication::setProperty("wtfml.testAgentDataDir", <临时目录>)` 隔离。旧版三层路径（`…\WTFML\WTFML\…`）在启动时一次性迁移：新位置已有内容就不动，旧目录只在搬空后 rmdir。

```text
agent/
  sessions/<uuid>.json | .enc        正文（消息/summary/usage/pendingApproval/autoExecuted）
  sessions/<uuid>.meta.json          标题/时间/固定/加密/skill/instanceLock/哈希/删除状态
  sessions/<uuid>.state.json         统一任务状态（schema 2）：incident（id/起因/开始时间/crashKey）、阶段、
                                     诊断摘要、证据指纹表、loadedSkills、事务 id、验证里程碑、计划快照、
                                     撤销引用、本会话写入流水与 mods.resolveProject 认领记录
                                     （旧档自动迁移；坏档隔离为 .state.json.corrupt；更新版本写的档不覆盖；
                                     删会话时一并删掉）
  sessions/.recovery/<uuid>/         稳定点快照（最多 3 份）
  artifacts/<uuid>/<id>.enc + .meta.json   模型可读 artifact（DPAPI，meta 只有大小/哈希）
  attachments/<uuid>/<id>.img        用户显式附加的图片与文本
  cache/<uuid>/nested/<sha1>.json    本会话的嵌套 JAR 声明缓存（删会话一起删）
  transactions/<tx-id>.json + <tx-id>/   修复事务记录与附属目录（带 sessionId，删会话一起删）
  transactions/loader-<id>/          加载器切换快照（带 sessionId，删会话一起删）
  transactions/installs/install-<id>/    加载器安装记录（带 sessionId，删会话一起删）
  staging/<tx-id>-* / bisect-<tx-id>-*   模组修复与二分暂存目录（随关联事务一起删）
  workspaces/<ws-id>.json + <ws-id>/logs 测试启动/修复工作区登记与日志（带 sessionId，删会话一起删）
  repair-cases/<uuid>.json            本地修复病例库（默认关闭，只存结构化字段）
  backups/maintenance/<id>/original.enc + meta.json   旧维护备份（#129 起冻结：只读，不写不删）
  mcp/servers.json, mcp/confirmations.json            MCP 配置与确认记录
  logs/
```

`logs/` 里是按会话落盘的诊断日志（见 §8.0.1），文件名就是会话 id；删会话时与正文、快照、附件、缓存、artifacts、关联事务与暂存、工作区登记/日志（及当前游戏目录下对应的物理副本）、处置状态一起删掉。

### 6.2 元数据与消息

消息状态 `complete/streaming/interrupted/error/tool_pending/awaiting_approval`；审批只存请求、不存「已批准」，重启后作废；重开旧会话时作废过期审批不刷新它的 `updatedAt`（不把它顶到列表最上面）。完全访问档自动执行的记录存进正文 `autoExecuted`（含 `call.id`、工具与摘要、还原句柄、还原状态与消息锚点 `afterMessageId`），重开会话时插回对应工具卡之后。正文 8 MB / 2000 条上限，上限按明文计（加密会话的 `.enc` 在盘上多出 DPAPI 头，存与载用同一口径）。正文的 `summary` 存摘要压缩状态（`schema=1`，见 §7.3），与完整消息一起留给重启后继续使用。

会话元数据带 `unfinished`：这一轮收尾时还有没提交也没回滚的事务就置 true，会话列表在标题前画一颗警示点、悬停提示写「还有没提交或回滚的修复事务」；事务收尾后的下一轮结束时回 false。

消息新增 `attachments`（只有 user 消息带）：每条只存元数据（`id`、`fileName`、`mimeType`、`bytes`、`width`、`height`、`sha256`），内容按需从 `AgentAttachmentStore` 读。解析出的 data URL 与附件正文挂在 `inlinePayloads` 上，只在一次请求的生命周期内存在，不进 `toJson()`、不进会话文件、不进日志、不进导出。旧会话没有这个字段时按空处理，不加版本号。

### 6.3 原子写、快照与损坏隔离

正文先写、元数据后写，`QSaveFile` 原子提交；稳定点保留最近 3 份快照；正文损坏改名隔离，不当空会话覆盖；启动时 `streaming` 恢复为 `interrupted`。

### 6.4 artifacts

模型可读 artifact 只存脱敏内容并 DPAPI 加密；本地原始存档 id 不在模型可见空间；`artifact.read` 每次重新脱敏；大文本 artifact 只存这次读取的窗口。单会话配额 64 MB，按会话目录里密文的总字节算：写之前先算，超了就拒绝新的 artifact（`artifact.read` 不受影响，删会话一并清掉）。

### 6.5 多实例隔离与会话锁定

首次实例工具调用锁定当前实例并先落盘；锁定后不接受模型传入的实例 id；换游戏文件夹/实例删除返回 `InstanceUnavailable`；显式切换需确认。

「锁定实例还在不在」按**当前游戏目录扫盘**那份清单判（与 `play.instances` 同一口径），不读主页那个「已安装版本」下拉框：下拉框按 `installingVersionIds()` 滤掉了正在安装 / 导入 / 补全的实例，而智能体自己发起的 `instance.repairCore` 正好把锁定实例放进那一份。实例清单变化时右上角胶囊跟着重画；锁不可用时错误里写明是换了游戏目录还是实例不在了，并允许在胶囊里重选同一个实例把锁重写一次。

### 6.6 导出、备份、删除

删除会话删正文（含损坏隔离的 `.corrupt-*`）、快照、附件、缓存（`cache/<id>/`）、artifacts、关联事务与暂存（`transactions/<tx-id>*`、`loader-*`、`installs/install-*`、`staging/<tx-id>-*` / `bisect-<tx-id>-*`）、关联工作区（`workspaces/<ws-id>*` 及当前游戏目录下对应的物理副本）、元数据、处置状态与该会话的日志（`logs/<id>.log` 与轮转旧档 `.log.1`），不删备份；关联事务处于 `committing` 或 `rolling_back` 时拒绝删除；活动会话先取消/等待，文件提交阶段拒绝强行中断；启动时清理已删除会话留下的孤立残留（及旧版共享 `cache/nested/`），保留活动事务、损坏会话与现存会话引用的数据；`owner=launcher/user/shared` 只删引用；来源会话删除后备份仍可恢复。

智能体备份（#129）写进当前游戏目录的 `versions/.wtfml/cache/backups/files/<id>/`：`wtfml-backup.json`（`kind=files`，记来源实例、`trigger`、会话 id 与标题、逐文件大小与 sha1）+ `files/<相对路径>`，不加密，目录先写暂存再改名发布。在「设置 → 游戏 → 启动器数据 → 管理存储空间… → 恢复数据」中可单独确认清理智能体文件备份。「自动清理旧备份」开着时，`fs.write` / `before-restore` / `repair.commit` / `resources.install` 这四种程序顺手做的备份落盘超过 7 天在启动时自动删，每个实例最新 5 份与活动会话的备份不动，`backup.create` 那份不自动删。

- 列表：实例设置「备份与操作」页的「从快照恢复…」把这个实例的智能体备份与 zip 快照按时间混排，行内写明来源与范围；`fs.write` 的写前备份按会话归一行，选中即撤销这次会话的修改（每个文件取会话里最早那份原文）。会话里先新建、后改写的文件按新增算：整组还原时删掉，不放回。
- 还原前的安全快照默认上限为 512 MiB。修复事务记录的实例和备份目录都匹配时，沿用原事务预算。备份页按当前文件大小估算占用，超出预算时可由用户单次提高上限，最高 32 GiB。智能体工具不自行扩容。流式备份按实际写入字节检查，超限不发布。实例和备份各自检查所在卷的剩余空间。
- 仅含启动设置的修复在通过实例检查后直接进入设置恢复。只恢复仍等于修复写入值的设置，保留用户之后的修改。设置写入失败时任务显示失败，已经恢复的文件保留。文件还原在提交前校验大小和清单中已有的摘要，撤销新增文件时在同一 Windows 句柄上复核文件身份和快照摘要，变化或无法确认时保留并列出。
- 智能体安装模组时在后台分块校验下载结果，取消后忽略旧任务的返回值。复制到工作区后的校验仍执行。
- 还原只覆盖列出的文件，其他文件与备份后新增的文件不动；路径逐段校验、途经链接拒绝；先给被覆盖的文件做一份还原前备份，写回或核对失败就把已写的改回、新建的删掉。运行中、正被复制/安装/还原或有备份任务时拒绝。
- 保留：每个实例最多 50 份、合计 1 GB，从最旧的删；最新 5 份不受大小限制，当前会话的不删；只清这一类，不碰 zip 与旧库。
- 写进修复事务工作区的 `fs.write` 不备份（那是副本）。
- 旧库 `agent/backups/maintenance` 照旧解密列出与还原，旧条目出现在当前游戏文件夹同名实例下；还原前备份一律写新格式。

### 6.7 整会话加密

可选 DPAPI 加密（`.enc`），标题与时间仍明文；加密失败保留明文并报错，解密失败不回退明文；加密只保护落盘，发送给模型的内容不变。`sessions/<id>.state.json` 在加密会话里不写证据摘要原文，只留指纹与 id 类字段。

切换开关只重写当前正文，新附件和新快照使用当前设置。开启后，在会话的「⋯ → 存储范围与迁移」中可加密已有附件和恢复快照。每份快照先校验原文摘要，再写入密文并更新元数据，最后移除旧明文。迁移中断后可重试。只有明确勾选且迁移成功时才会清理此会话的当前日志和轮转旧档。

### 6.8 附件（#389）

- 目录：`agent/attachments/<sessionId>/<attachmentId>.img`。加密会话用 `AgentSessionCrypto::encrypt()` 写；读时按 `isEncryptedBody()` 判定，不看会话当前的加密开关。删会话时整目录删掉（`completeDeletion()` 的清理列表里配 `attachments` 档名）。
- 限额：单条消息最多 8 个、合计 ≤ 20 MB；单图重编码后 ≤ 4 MB；单个文本 ≤ 256 KB；单会话 64 MB（先算后写，超了拒新增，已写好的照旧可读）。原图长边 > 4096 或总像素 > 16 M 直接拒，不静默缩。
- 重编码：读盘用 `QImageReader::setAutoTransform(true)`；长边 > 1568 等比缩到 1568；带 alpha 用 PNG，否则 JPEG q=88。EXIF、GPS、设备信息、文本块全部消失；代价是动图、HDR、ICC 色彩管理丢失，只收静态图。输入格式收 PNG / JPEG / WebP / BMP，GIF、SVG、HEIC、TIFF 明确拒绝并给原因。
- 采集与落盘：选文件或拖入时先过尺寸闸门再解码进内存，**发送时**才重编码、预检、落盘。落盘只存副本、不留原路径：原文件之后改名删除都不影响已发与回放。
- 模型能力：图片能不能发只看接口给的结论（`GET /models` 里模型自己声明的，或发一张 2×2 像素图实测一次，见 §5.1）；内置目录的 `supportsImages` 只作界面提示。`imageInput` 设为 `yes` / `no` 时以用户声明为准。
- 文本附件过 `AgentRedaction`（与输入框里打的字同一套）；图片过不了脱敏，外发确认里写明。

限制：附件在历史里每轮重发，一轮多次工具调用就是多次重发；20 MB 附件每轮约 27 MB 请求体（base64 膨胀 1.33 倍）。

## 7. 上下文管理

### 7.1 环境快照

每轮带界面语言。标准模式在首条消息中附上可读取的锁定客户端实例概况，包括名称、游戏和加载器版本、模组数量，以及可用的内存和 Java 信息。严格外发模式默认省略概况，包含 HUD 的首轮消息。用户可在实例菜单预览具体字段和值，选择「加入输入框」后仍能逐项删改。取消预览会保留原稿。

### 7.2 预算

启动时会刷新当前内置服务模型的自动上限。保存过手动上限或服务接口明确给过上限的配置沿用已有值。旧配置仅迁移已知的旧默认组合 `32768 / 4096` 与 `65536 / 4098`，其余数值按手动配置保留。聊天请求的最大输出随本轮剩余窗口收紧，摘要请求使用预算预留的输出上限。

保守估算 token（CJK 1、ASCII 0.3、其它 1）。输入预算预留 `min(maxOutput, contextWindow / 4)` 的输出空间。安全余量取 512 token、窗口的 1% 和有效输入估算的 5% 中的最大值，比例向上取整。系统提示、工具定义和投影后的消息都计入输入估算，超出输入预算时由摘要压缩处理。

**在线校准**采用聊天回复中的实测输入用量。只记录原始估算达到 2048 token 的样本，取最近 5 次实测值与原始估算的最大比值，最低为 1，最高为 4。聊天、压缩请求和工具结果的预算都应用这个比值。换会话、端点或模型时重新采样。仅因校准被拒时，下一次重试或发送新消息会清空校准窗口。重试可以从已完成的工具结果续接。

### 7.3 摘要压缩与长会话提醒

上下文接近上限时，先让模型把此前的对话写成交接摘要，再用摘要替换早先历史。压缩替代了按轮滑动与省略说明：两次压缩之间，请求开头保持不变，服务端前缀缓存能继续命中。

- **触发**：发送前估算的输入达到输入预算的 85%，先压缩再发送；一轮之中（两次工具调用之间）同样适用，压缩后继续这一轮；端点返回上下文超长错误时压缩后重试一次。摘要覆盖点之后已经没有更早的消息可压时不再触发，直接按预算判断发不发。
- **压缩请求**：用当前配置和模型发一次不带工具的请求，系统提示是 `assets/agent/prompts/compaction.md`。提示词是固定四节模板（`## Goal` / `## Diagnosis` / `## Pending` / `## Unresolved`）、硬上限 300 词、工具名一律点号形式；摘要正文只写诊断与待办，不复述机器状态。这次请求按 R14 记录，`purpose=compaction`；输出额度同时受模型配置上限和当前上下文预算限制。记录放不下时先把每类消息的字符上限逐级收紧（1/2、1/4、1/10），收紧到头仍放不下才失败。
- **程序状态块**：压缩那一刻由控制器现算一段固定英文状态块（`AgentSessionStateBlock`），拼在摘要前缀最前面，压缩请求里也带同一份。内容：锁定的实例、活动事务与工作区 id、计划是否已批准与已执行/失败步数、已加载的 skill 列表（`Loaded skills`，注明正文随这次交接原样带回、另要别的用 `skill.load`）、**本会话写过的文件清单（工具 | 路径 | 事务；直写原实例的单独标明并带撤销备份 id）**、已采到的证据 id、已封口的调用签名、`mods.resolveProject` 里文件名与平台版本号不一致的条目。状态块由程序写，不进模型摘要、在投影里不被截断，两次压缩之间不变（保住前缀缓存）；模型被要求不重述、不推翻它。压缩时给状态块一个 token 上限（压缩时前缀预算的一半）：超了就对半砍写入流水、封口签名、证据 id 与不一致条目的条数，并写明还有多少条没列——不砍它就会把交接摘要挤成一个省略号。
- **写入流水**：写类工具每成功一次，执行控制器往会话的处置状态追加一条（工具、相对路径、事务/工作区、撤销备份 id、时间），与证据、计划存在同一份 `sessions/<id>.state.json` 里，压缩时整段进状态块。加密会话落盘时路径与认领到的文件名同证据摘要一样不写。
- **压缩后发给模型的内容**：系统提示（`core.md` + skill 索引）、工具定义（稳定前缀不变），然后是状态块、摘要与最近用户原话拼进的那条用户消息，再接摘要覆盖点之后的原始消息（包括最近一组完整的工具调用）。前缀预算（摘要 + 最近原话 + 状态块）在压缩那一刻定下并随摘要状态存盘，之后不跟在线校准系数变（系数翻倍以上时改回现算，前缀缓存作废也无所谓）；摘要另有 600 token 保底，状态块占满时前缀可以越过 10% 这一档。轮中压缩补出的那条用户消息带着本轮用户消息的附件；捡回的 skill 正文按输入预算的一半封顶，放不下的整块留给 `skill.load` 重载。投影不产生 system 消息、不出现连续两条 user、不留孤立工具结果。
- **会话文件**：保留完整原始消息，压缩只影响发给模型的内容。摘要存进会话正文的 `summary`（`schema=1`，含 `summary`、`coveredThroughId`、`compactCount`、`summarizedAt`、`stateBlock`、`prefixBudget`），重启后继续使用，不重复压缩。
- **兜底**：压缩请求遇上下文超长错误、返回空摘要、摘要被单次输出上限截断（`finish_reason=length`，半份交接摘要会把没写完的部分当成结论），或压缩后仍放不下本轮内容时，本轮停止，提示「上下文已超出模型上限，请新建会话。」并给「新建会话」按钮；不再自动另起一段。压缩请求遇到 429、5xx、超时等其他错误按原分类报出，可重试的保留重试入口。
- **提醒**：发生压缩时在对话里插一行「早先的对话已压缩为摘要。」；本会话压缩过，或上一次请求的输入达到预算的 70% 时，输入框上方显示提示条，右侧给「新建会话」按钮。新建会话后不再显示。HUD 不显示提示条。

每轮发出去之前把用量报给控制器（`AgentLoop::contextBudgetUpdated`，0–100），供提示条判断。

限制：估算按字符启发式，不等同于服务商的 tokenizer；在线校准只按最近几次的实测比值放大，仍可能低估一次从未见过的内容形状。真实上下文是否放得下以端点为准：端点报上下文超长时照 7.3 压一次再重试。

### 7.4 消息转换

内部消息转 OpenAI：system、user/assistant 文本、assistant `tool_calls`、tool 结果带 `tool_call_id`；工具结果是 JSON：`ok`、`summary`、`data`、`error?`，`data.evidence[]` 是证据。

带附件的 user 消息（#389）：至少有一张图发得出去时 `content` 是 content-parts 数组（先 `{"type":"text"}` 再 `{"type":"image_url"}`），只带文本附件时仍是字符串（正文后接 `[Attached file: 名称 (N bytes)]` 与附件正文）。读不到的附件按消息内序号占位（`[Image attachment #1 not sent]`），这一轮照发。压缩上下文时用序号代替文件名，保留字节数或图片尺寸。assistant / tool 消息永不带附件。附件的 token 估算按元数据算（文本按 UTF-8 字节 / 3，图片按 512×512 块数、上限 1600），不读盘。

发给模型前统一做一次配对清洗（`AgentContextBuilder::pairToolMessages`，压缩投影共用同一个函数）：按「一条 `Assistant(tool_calls)` + 紧跟的连续 Tool 段」逐批匹配。位置不对的 tool 结果（排在调用之前、中间夹了别的消息）、空 `tool_call_id`、同一个 id 的重复结果都丢掉；没有结果的 `tool_calls` 去掉（正文留着）；调用被剥光且没有正文的 assistant 整条不发。端点要求每个 `tool_call_id` 都有结果、每个结果都紧跟在它的调用后面、不出现空 assistant，不配对会整轮被拒。`AgentLoop::setHistory()` 用同一套划批：旧会话里缺席的结果补一条 `status=error` 的 tool 消息，不静默把调用剪掉。

模组版本列表按会话、项目与实例的游戏版本和加载器缓存，版本类型筛选及分页在本地完成。已解析的版本号误填到项目号时，直接指出对应的项目号；平台找不到项目时返回可纠正的参数错误。依赖图按实例清单和目标环境复用，清单变化后重建。兼容性分析按排序、去重后的问题计数，优先返回前 20 条，文件清单通过 `filesArtifactId` 获取。问题分页省略 `offset` 时从最严重的问题开始。

工具结果的上限按输入预算的 1/8 计算，夹在 2000～12000 token 范围内，再按可用预算和校准比值收紧。本批实际下发的工具含 `artifact_read` 时，超限结果可以整份写成模型可读 artifact。返回消息保留本次 `summary`，在 `data` 提供 `artifactId`、`chars`、`estimatedTokens`、`tool` 和 `suggestedLength`（单位是 `artifact.read` 的 `length` 那个字符数，按 token 上限的 3 倍换算），并标 `truncated: true`。指针统一保留 `data.budget`、`evidenceIds`（`data.evidenceIds` 与 `data.evidence[].id` 的并集，最多 20 个）和 `errorCode`；结果里的正文已经存成模型可读 artifact（`fs.read` 的大文件）时不再裹第二层，指针直接指向那一份。登记了关键字段的工具（`repair.verify`、`instance.testLaunch`、`mods.listVersions`、`mods.analyzeCompatibility`、`logs.readRange`、`logs.search`、`fs.read`、`diagnostics.crashSnapshot`、`logs.tail`、`mods.dependencyGraph`、`mods.listIssues`、`mods.verifyFiles`、`mods.resolveCompatibleSet`）另在 `data.keyFields` 给出 3–8 个关键值：路径 `a.b` 取嵌套对象，`a[].b` 取数组前 3 项，单格字符串截到 240 字符，紧凑 JSON 超过 240 字符的对象整格丢掉，取不到的字段不写。没登记的工具不带 `keyFields`。模型通过 `artifact_read` 按 `offset` 和 `length` 分页，省略长度或请求超过当前上限时按上限分页。回读通过 `nextOffset` 给出下一页的起点，末页返回空值。`artifact_search` 每条命中只回命中处前后 200 字符的片段（超长单行不再回行首 500 字符），并给命中处的绝对偏移 `matchOffset`，接着读就按它定位；同一超长行内相距超过片段半径的多处命中分别返回。相邻不同行命中的上下文窗口重叠时并成一段（`hitLines` / `hits` / `lines` 写清这一段覆盖哪几行），单次结果受 `maxChars`（默认 8000，1000–32000）约束：放不下的段不返回，`truncated=true` 并给 `nextOffset`（把 `nextOffset` 传给本工具的 `offset` 可继续翻页检索，或传给 `artifact.read` 精读原文）。回读页直接返回，每次重新脱敏并走当前外发策略。同一会话用规范调用与结果内容的指纹复用已存 artifact 的 ID 和大小，仍保留本次摘要与调用 ID。最多记住 64 条，写入或切换会话、模型、端点时清空。未下发回读工具或存储失败时返回原结果。

系统提示（`core.md` + skill 索引）先于历史消息。界面语言、工作流状态与启动器自动附上的 skill 正文在新用户轮记录，随该用户消息的 `modelContext` 追加。历史投影沿用已经发送的用户轮快照。压缩说明这类本地 system 消息只在界面显示，不进请求。

压缩生效后，用户消息前面带固定英文摘要前缀（`Summary of the earlier conversation (original messages were compacted):` + 摘要正文 + 按从旧到新排列的 `Recent user messages (oldest first):`）。窗口从 assistant 开始时，另起一条用户消息放这段摘要并固定附带覆盖点前的最后一条用户原话，不随后续轮次变化。

工具定义按内置工具、MCP 工具以及各组的名称排列。同一会话、配置、端点及模型内，已有工具维持相对位置，新增工具追加；工具移除或定义变更时，按当前注册表更新。统一会话下发全部内置工具（含 `play.*` 与 `skill.load`）加 MCP 工具；`command.diagnose` 仅在「允许诊断命令」开启时下发，`game.*` 仅在开启「游戏内提问」时下发。游戏内提问那一回合只下发 `game.*`、`web.*`、`skill.load` 与 `workflow.reportBlocked`（§9.1.1）；服务端会话与客户端会话各自按作用域收窄（§9.1.1）。

## 8. 运行时

### 8.0 执行控制器（模型的命令与被执行的工具之间的那一层）

`AgentLoop` → **`AgentExecutionController`** → `AgentCompositeToolEngine` → 各工具引擎。模型只说"下一步要做什么"，"这一步此刻能不能做"由这一层判：

| 管什么 | 行为 |
| --- | --- |
| 状态机 | `collecting → diagnosing → solution_ready → (verifying) → completed`，另有 `blocked`（模型显式上报缺能力/权限/信息）与 `failed`；状态行跟着对话显示 |
| 参数校验 | 派发前按注册表 JSON Schema 判；错误指出具体字段与允许值，不派发。`minItems` / `items` 也照判。超长、越界、低于下限时把**实际值与上限**一起写进报错（`exceeds maxLength (2000 > 1024)` 这类），只说「超了」模型不知道要缩到多少。未知字段的报错除列出允许字段外，还给出编辑距离 ≤3 的最接近字段、这个字段实际属于哪个工具（`contextLines is a field of artifact.search, not of this tool.`），以及一份按 schema 生成的「改对后的完整参数」示例；工具登记了 `AgentToolSpec::argAliases` 的别名（`lines` → `lineCount`、`limit` → `maxMatches`）时，只读/联网读工具直接接受并在结果的 `data.argumentNotes` 记一笔，写类工具照旧拒绝并说清正名。计划提交时静态参数为空也要校（没有前置 `repair.begin` 而缺 `transactionId` 时提交即被拒，不拖到执行期）；前置 `repair.begin` 存在时省略 `workspaceId` / `transactionId` 视为合法，执行期按活动事务自动注入 |
| 模型视图的 schema | 发给模型的那一份去掉 `maxLength` / `minLength` 与 0/1 的 `minimum` / `minItems`（#317 工具定义压缩），以及默认冗余的 `additionalProperties: false` 与空 `required: []`；本地校验仍用完整 schema（未知字段照旧拒收，报错里点名正确写法）。≤ 2000 的长度上限用最短的括号短语补进该字段的 `description`（` (max N)` / ` (non-empty)` / ` (min N)` / ` (min N item)`），本来就填不满的大上限不写。`workflow.reportBlocked` 的 `task` / `detail` 上限 400 / 2000 字，计划 `goal` 1000 字、步骤 `reason` / `rollback` 600 字 |
| 调用预算 | 按工具计次。按**故障事件**计的（`diagnostics.crashSnapshot` / `diagnostics.crash` / `crash.readFull`）整个处置只给一次，现场指纹变了（又崩了一次、文件被改过）就当新现场、旧额度作废；按**状态**计的（`mods.analyzeCompatibility`、`logs.*`、`instance.testLaunch` 等）在写盘/启动/事务之后回额度。用完回一条带 `workflow.requestBudget` 提示的错误，不是硬拒绝。`repair.verify` / `instance.testLaunch` 失败时自动给 `diagnostics.crashSnapshot` 追加 1 次（现场已被这一轮改动过，原来那份快照不再代表现在），不用再走 `workflow.requestBudget`。**可见化**：`Limits` 里有预算的工具，每条结果（同步、审批放行、异步完成三个出口）都带 `data.budget {tool, used, limit, remaining}`，不限次的工具不带。**替代路径**：预算用尽的错误在申请额度之外再给一条不用额度就能走的路 —— `logs.search` 指向 `artifact.search`（上一次测试启动或验证的日志已经存成模型可读 artifact，id 在结果里的 `logArtifactId`），`mods.analyzeCompatibility` 指向 `mods.listIssues` / `mods.dependencyGraph` |
| 追加预算 | `workflow.requestBudget({tool, reason, extraCalls})`：写明理由才批，批多少记进审计。只读工具（`ReadOnly` / `NetworkRead`）在「自动审批」/「完全访问」档自动放行，一次固定给 2 次，结果带 `autoApproved: true` 与 `requestedCalls`；「逐项确认」档与写类工具按请求的 `extraCalls` 批。执行控制器的权限档由 `AgentController` 从 `AgentSettings::permissionMode()` 同步，缺省 `Ask` |
| 重复检测 | 工具名 + 规范化参数完全相同且 `epoch` 未变 → 直接回上次结果（`reusedRepeat=true`），不派发。只对只读/联网读成立；写与启动每次都真执行。同一个 assistant 消息里（同一批）同参的重复调用也只执行一次：后发的直接复用本批上一条结果，**成功失败都算**，不把同一个错再撞一遍。`missing_required_context` 例外（补上下文后要能重跑）；写工具一出现就清空本批复用表，`epoch` 变化时整表失效（读→写→读 不拿写之前的旧内容）。复用说明只带一句前缀，不随复用的复用一层层叠加 |
| 状态失效 | 成功的写/启停/测试启动/事务开合让 `epoch` +1，同时清掉去重缓存与按状态计的预算 |
| 硬错误封口 | 同一次调用（含参数）上次回的是不可重试错误 → 不再执行第二次，直到状态变化。封口结果带回上一次的 `previousErrorCode` / `previousSummary`，模型分得清「同一个错」与「被同批兄弟调用连坐」；参数被 `$from` 改写过的那一发封的是**模型原始签名**，回 `invalid_arguments` 并带 `planStep` |
| 写操作工作区 | 事务模式下 `fs.write` / `mods.setEnabled` / `mods.installFix` 不带 `workspaceId` 直接拒。`mods.remove` 也只操作活动事务工作区。`mods.installFix` / `mods.remove` / `mods.setEnabled` / `fs.write` / `settings.set` 调用省略 `workspaceId`、`repair.verify` / `repair.finish` 省略 `transactionId` 时，执行控制器按锁定实例的活动事务自动补上；显式值不覆盖，没有活动事务时不注入、维持原报错。带上的 `workspaceId` 必须属于一个**还在活动**的事务：`mods.setEnabled` 与 `mods.installFix` 都查事务记录，已回滚 / 已提交 / 查不到时回 `transaction_conflict`，不再让旧计划里的引用把写操作派到早已结束的工作区（那里同名文件可能已是 `.disabled`，报出来的是一条指向文件名的 `not_found`） |
| 计划参数引用 | 计划里的参数可以写成 `{"$from":"step:N.result.data.<字段>"}`：提交时只校验写法与顺序（只能引用前序步骤，静态字段照旧逐个校），执行到那一步之前由这一层从上一步结果里取值。取不到就回 `invalid_arguments` 并指出步骤号与字段，不要求模型猜一个还没生成的 `workspaceId`。提交时缺 `transactionId` / `workspaceId` 的报错直接把模板写出来（`{"$from":"step:0.result.data.transactionId"}`）并指明是第几步 `repair.begin` 的输出。步骤结果按步号覆盖（同一步重跑以最新一条为准），`workflow.submitPlan` 成功时整份清空 —— 引用只能指回**本次**计划里那几步，不会解析到上一份计划留下的同号结果。解析出的 `transactionId` 与当前活动事务不一致时回 `transaction_conflict`，不派发。模型这一发已经自己填了真值（非空字面量）的引用字段照它给的走，不再被上一步的结果覆盖，步骤结果断档也不会因此拒执行。计划步骤可以省略 `workspaceId` / `transactionId`（只要前面有 `repair.begin`），执行控制器按活动事务自动注入；`$from` 继续支持，解析出的值优先于注入。步骤结果里的 id 类小标量（`transactionId` / `workspaceId` / `loaderId` / `installedLoaderId` / `backupId` / `recordId`）落进状态文件的 `plan.stepOutputs`，重启读回时填回步骤结果；提交新计划与事务回滚时一起清空。直接调用里带 `$from` 占位（当前不在计划步骤解析路径上或不在计划引用字段里）会被明确拒绝并回 `missing_required_context`，说明占位符只在计划步骤里由启动器解析，不把字面对象当值传给工具 |
| 结果入账 | 同步返回、逐次审批放行、本会话放行、异步完成四个出口走同一处记账：计划步骤结果、证据、事务/工作区、里程碑、阶段与操作流水。审批或异步拿到的 `repair.begin` 结果同样入账，下一步的 `$from` 才取得到 `workspaceId`；复用证据的步骤也按步号记一份完整 `data` |
| 审批与状态 | 放行后只有真的改了实例状态（写盘 / 启停 / 启动测试 / 事务）才让 `epoch` +1；只读平台查询放行后去重缓存与按状态计的预算都保留 |
| 受阻终止 | `workflow.reportBlocked` 把工作流推到 `Blocked`，此后 `workflow.finish` 只要求 `report` / `unresolved` 非空，结论是 `needs_user`；不再要求已批准的计划、全执行、已验证 |
| 失败收尾配对 | 这一轮已经发出去、还没拿到结果的 `tool_calls`，在失败/取消/超限收尾时逐条补一条 `status=error` 的 tool 消息。不补的话历史里会留下没有 response 的 `tool_call_id`，下一次请求被服务端整轮拒绝 |
| 计划纠错 | `workflow.submitPlan` 本地校验失败只允许自动改一次，第二次之后一律拒绝并要求改为报告；不可重试的错误（含本地校验失败）同样计入硬失败，同一份计划原样再交直接拒绝，不再派发 |
| 阻塞上报 | `workflow.reportBlocked({task, reason, requiredCapability, detail, rootCause?, status?, evidenceIds?})`：`reason` 取 `missing_capability` / `missing_permission` / `missing_information` / `not_retryable`；可选带回 `rootCause` / `status`（仅 `needs_user`） / `evidenceIds`（核对后拆成 `citedEvidenceIds` 与 `unknownEvidenceIds`），记进状态与报告 |
| 错误分类 | 每次工具失败都带 `errorCode`（`invalid_arguments` / `missing_required_context` / `unsupported_operation` / `no_solution` / `network_error` / `not_found` / `permission_denied` / `integrity_failure` / `verification_failed` / `timeout` / `transaction_conflict` / `budget_exceeded` / `insufficient_space`）与 `retryable` / `maxRetries` / `needsEvidence` / `needsApproval` / `terminal`。`no_solution` 表示"这组候选里没有可行方案"，换候选可以再解，所以可重试且不终结；`verification_failed` 表示验证跑过了但没达到目标（不可重试、不终结，改了再验可以）；`budget_exceeded` 表示事务范围比批到的预算大（不可重试、不终结，调大 `diskBudgetMb` 或等用户确认那张卡后可以再来），`insufficient_space` 表示工作区所在卷空间不够（腾出空间才能再来，与预算和授权都无关）；平台没接入、查询没能开始回 `missing_required_context`，不套 `network_error`。封口判据看 `terminal`，不看 `Agent::ErrorKind` 那一个抽屉；没有码的工具错一律按"不可重试"处理，不猜成可重试。模组工具（`mods.*` / `instance.repairCore`）逐条给码：缺参与参数格式错 `invalid_arguments`、宿主/平台未接入与没锁实例 `missing_required_context`、工作区不属于活动事务 `transaction_conflict`（说清事务 id 与状态）、联网失败 `network_error`、哈希不符 `integrity_failure`、超出自动修复范围 `unsupported_operation` |
| 拦截点归码 | 这一层自己拒绝的调用也带码：工具表里没有的名字、未按配置下发的工具、计划纠错用尽、同一次调用已封口、工具预算用完都归 `unsupported_operation`（授权解不开，只能换一条路），参数不合法归 `invalid_arguments`（改参数可以再来），`$from` 取不到值归 `missing_required_context`。调用未下发的 `command.diagnose` 或 `web.*` 时分别说明诊断命令未开启或未配置联网搜索。码的 `retryable` / `terminal` 一起铺进 `data`，模型不必只凭句子猜能不能再试。工具表里没有的名字会附带编辑距离最近的一个线上名（「是不是想用 X？」），差得远的只说「未知工具」；候选取当前可用清单里复合引擎真能处理的工具（含 MCP）。计划步骤里的未知工具名列出编辑距离最近的 3 个合法内部名，并提醒内部名用点号写法。这类失败同时带 `cardReason`，工具卡上不出现给模型的原句与 `rejectedBy` / `hint` 这些记账字段 |
| 计划续做 | 一步失败后写工具全部被闸住（`play.*` 不受这条闸限制），拒绝理由里写明「失败的是哪一步 + 失败摘要 + 现在能做什么」（`workflow.amendPlan` 改剩下的步骤，或 `repair.finish` 回滚）——只说「不能继续写入」模型只能重交整份计划（#304）。**可重试的失败例外**：`transaction_conflict`、工作区登记失效（结果带 `workspaceRegistrationInvalid`）、`network_error`、`timeout` 归为原地重试类，计划不转失败、这一步的批准仍然有效（不重新审批、不重开事务），模型可以把同一步（同工具同参数）原样重发，最多 2 次，第 3 次失败才转 `Failed`（失败原因里写「已原地重试 N 次」）；执行控制器对这几类不立即封口，次数用完才封。用户拒绝或策略阻断（`Cancelled` / `Blocked`）记成 halted：不推进步号、不把计划判死，`statusJson` 带 `haltedSteps` / `haltedReason`。`workflow.amendPlan` 只换未执行的步骤：已执行步数、步骤结果与证据不动，引用沿用原计划步号，改完回待批准，步号从停下的地方继续；成功结果带 `startIndex`（0-based 已执行步数）；越界引用报错写明已完成步数、本次剩余起始索引、合法索引范围与按当前步骤数改写后的完整 `{"$from":"…"}` 示例；`amendPlan` 缺验证步时，实例有活动事务就自动补一步 `repair.verify`（`transactionId` 引用原 `repair.begin` 步），没有活动事务则报错附可复制的修正模板；`workflow.submitPlan`、`workflow.amendPlan` 与 `repair.finish` 不受「已失败」这条闸影响。`workflow.finish` 因计划未执行完被拒时列出已完成与还差的步骤。`repair.finish(action="rollback")` 成功后工作流回到 `collect`：失败的那份计划作废（步骤、目标、批准状态与失败原因清空，证据留着），`repair.begin` 这类写工具不再被「计划已停在这一步」拦着，可以直接重新规划或单步做 |
| 证据新鲜度 | 采集类工具（`diagnostics.*` / `instance.context` / `mods.list` / `mods.analyzeCompatibility` / `loader.inspect` / `java.list` / `instance.integrity`）的结果带采集当时的**现场指纹**（模组清单 + 版本 json + 日志尾 + 崩溃报告 + config 顶层文件）。同一签名再调时指纹没变就回一条"证据仍有效"的短结果（`reusedEvidence=true`），不重采；指纹变了或算不出来就照常重采。上一步若是已知写工具（`mods.setEnabled` / `mods.installFix` / `mods.remove` / `settings.set`），且现场指纹正好停在那次操作之后，只对该操作证明无关的采集工具复用旧证据，并在结果里写 `stateChange` 与 `newInformation=false`；未知变化一律重采。这一条跨回合、跨重启成立 |
| 处置状态 | `sessions/<id>.state.json` 是 schema 2 的统一任务状态：`incident`（id、起因 `reason`、开始时间、`crashKey`）、阶段、诊断摘要、证据指纹表、`loadedSkills`（已加载或已附上的 skill id）、事务 id、验证里程碑、计划快照、撤销引用、本会话写入流水（`writes`：工具、相对路径、事务/工作区、撤销备份 id、时间）与 `mods.resolveProject` 认领记录（`resolvedProjects`：文件名、平台版本号、项目号）；`transaction.id` 只放 `tx-…`，工作区向 `AgentRepairTransactionStore` 现查，不存副本。所有新处置走同一入口（`AgentController::startIncident()`：作废计划、清执行账本、写一份带起因的 `fresh()` 状态），切回已有会话走 `AgentController::resumeIncident()`：没有状态文件、读坏了或换过实例都按 `fresh()` 重来，证据不跨会话沿用。起因记在 `incident.reason`，收成三种：`new_session`（新建会话、补建会话）、`new_crash`（崩溃卡片转发、会话内发现更晚的新崩溃在回合结束自动开始）、`user_new_problem`（`workflow.startNewIncident`、会话内切换实例），旧档迁移过来的是 `legacy`。`crashKey` 由 `AgentCrashSnapshot::crashKey()` 统一算为 `instanceId + "|" + 报告文件名`（无报告时取 `"exit@" + 退出时间（UTC，秒）`）：崩溃卡片按同一 `(instanceId, crashKey)` 判重切回已有会话，卡片拿不到报告时用 `exit@` 建会话，会话内检测拿到报告文件名后补写，判重以补写后为准；会话首次发现锁定实例真实崩溃时并入当前处置、保留计划与证据，并在该工具结果末尾自动附上 `crash-rescue` 与 `repair-plan` skill；发现更晚的新崩溃时先在结果标 `newCrash: true`，回合结束且本处置无活动事务时自动开始 `new_crash` 新处置，下一条用户消息自动附上这两个 skill；重开已有 `crashKey` 的会话时如未加载也会自动附上；事务工作区里的测试启动崩溃不写 `crashKey`。同会话、同实例的 `new_crash` / `user_new_problem` 新处置清空事务授权器里的事务绑定。重启读回时按 `stage` 恢复执行阶段（映射不出时回退 `collecting`）；用户只说"继续"时把已知进度压成固定英文说明放进用户消息的 `modelContext`（不进 `content`），发一次就清。加密会话落盘时不写证据摘要原文与计划目标原文。旧档（schema 1）读取时自动迁移、不回写；坏档隔离为 `.state.json.corrupt`（只留最近一份）；更新的版本写的档本次运行内不覆盖 |
| 证据 | 每次调用的 `evidence[]` / `evidenceIds` 收进一份账（`evidenceIds()`），操作流水进 `operations()`。各子引擎的证据 id 都从 `E1` 起编，这一层在记账前按本次事故重编成全局唯一的 `E1`、`E2`、`E3`…（`evidence[].id` 与 `evidenceIds` 同步替换，每条补一个 `tool` 字段，碰撞检查不计 `m_workflow` 里的未重编本地 id），并把重编后的列表同步回 `AgentWorkflow::evidenceIds()`；`workflow.finish` 与 `workflow.reportBlocked` 引用的每个 `E<N>` 因此能对回具体工具 |

限制：这一层不执行工具、不读盘；权限档裁决、计划闸与事务工作区授权器仍在复合引擎里。

### 8.0.1 会话日志（诊断入口）

`agent/logs/<sessionId>.log`，**文件名与会话文件同名**（`sessions/<sessionId>.json` ↔ `logs/<sessionId>.log`），一行一条、`时间 类别 内容`，类别包括 `session` / `send` / `tool` / `approval` / `autosafe` / `error` / `compaction` / `elevation` / `request-usage`。`compaction` 行只记摘要长度、压缩次数和覆盖点，不记摘要正文。记的是过程中的决定：工具发出去与回来的 `call.id` 与状态、审批请求与被谁点掉（含自动审批/完全访问未自动放行的原因）、事务工作区授权绑定与失效、`turnFailed` 的 `kind`/HTTP/是否可重试/服务端原话、兼容分析的扫描耗时。凭据一律过 `AgentRedaction`；超 8 MB 轮转成 `<id>.log.1`（只留一份旧档）。

加密会话的用户消息、会话标题（取自首条消息）、工具参数与结果摘要不落原文，只写 `sha256:<32 位十六进制>` 指纹，键名相应换成 `textHash` / `titleHash` / `argsHash` / `summaryHash`（#215）。类别、工具名、计数、审批 id、授权状态与拒绝理由照旧是明文：它们来自代码常量，不是用户写的正文。

每次聊天 HTTP 请求结束后，写入一条 `request-usage` 记录。客户端在流式请求中要求返回用量。

端点拒绝该选项时**不解析错误体判断**：只要请求带了 `stream_options`、又收到 400 或 422，就去掉该选项重试一次（中文报错、只回 `Invalid request`、FastAPI 的 422 都走这条路）。重试成功即认定该端点不支持，把结论写进配置（`AgentProviderProfile::streamUsageUnsupported`，落盘），以后不再发送；重试仍失败则报重试那次的错误，不记结论。

评测读取 `时间 request-usage ` 之后的紧凑 JSON。记录 `schema` 为 `1`，其余字段如下。

| 字段 | 含义 |
| --- | --- |
| `requestId`、`model` | HTTP 尝试的唯一 ID 与模型 ID。兼容重试使用独立 ID |
| `purpose` | `chat`（普通对话）或 `compaction`（摘要压缩请求） |
| `systemPromptHash`、`toolsSchemaHash`、`toolsOrderHash` | 线上系统提示、按名称整理的工具定义、按下发顺序排列的工具名的 SHA-256 |
| `messageCount`、`durationMs` | 实际发出的消息数与该 HTTP 尝试的耗时 |
| `promptTokens`、`cacheHitTokens`、`cacheMissTokens`、`completionTokens` | 服务商用量。`-1` 表示未知，`0` 表示明确返回零值或由已知值算得零值 |
| `responseModel` | 可选。响应顶层 JSON 的 `model`，即服务端实际服务的模型；网关会改写请求里的模型。响应没带这个字段时整条记录不写它，读取方按「未返回」处理。`schema` 仍是 `1` |

失败、取消、兼容重试与压缩请求各记一条。会话正文的 `usage` 累加已知的 token 数，`usageRequestCount` 记录累计覆盖的请求数。旧会话保存的最后一笔快照在收到首条新记录后由新累计值替换。评测从 `<id>.log.1` 和 `<id>.log` 按先旧后新的顺序读取，汇总命中率时使用同时具备提示和命中 token 数的记录，并统计缺失用量的请求。

限制：日志只保存在本机，不随会话导出；`session=` 这类键会被脱敏器当成凭据遮掉，所以头部用 `id=`。请求用量记录只含模型 ID、哈希和计数，提示词、工具原文、响应正文和密钥均不写入该类记录。

### 8.0.2 请求前缀诊断

以 `WTFML_AGENT_PREFIX_DIAGNOSTICS=1` 启动后，`prefix-diff` 行记录实际请求的 `system`、`skill`、`tools`、`history`、`dynamic` 五块 SHA-256，以及相邻请求首个改变的区块。消息索引从该区块的第 0 条开始。只增加尾部消息时，首变区块为空。`purpose=compaction` 的压缩请求不参与前缀比较（不写记录，也不更新上一次快照）。重新切换会话、配置、端点或模型时开始新一组对照。诊断默认关闭。

限制：区块哈希用于定位客户端请求变化。缓存命中率按服务商报告的请求级用量计算。

### 8.1 状态机

`Idle → Preparing →（需要压缩时 Compacting → Preparing）→ Requesting → AwaitingApproval / ExecutingTool → Completed / Failed / Cancelled`。同会话只运行一轮请求。同一批工具调用里，连续的只读/联网读调用可以并发派发（见 §8.5），写操作之前一律等在飞的调用回来。重复提交正在执行的相同计划时返回当前进度。

取消时，这一轮已经发出去、还没拿到结果的工具调用逐条补成 `status=error`、`data.notExecuted=true` 的消息写进会话；这种情况下可以重试。旧会话里缺失结果的调用只在请求里补一条「不可用」，不重新执行工具。只有请求在途（这一条 assistant 还在流）时取消才把它标成中断；压缩、工具执行、待审批阶段取消时，上一步已完成的 assistant 保持原样，不改标、不覆盖历史与界面。

### 8.2 一轮的步骤

校验配置/密钥/实例 → 构建上下文 → 流式接收 → 合并文本/推理/工具调用 → 无工具则完成；有工具则校验名称/参数/风险 → 审批/执行 → 结果回灌继续。

终止条件（步数用尽、连续复用停机、会话调用上限）命中时先发一次**不带工具表**的收尾请求（`purpose=closing`），要模型用已有证据给出结论与待办；拿到正文才结束这一轮，并照旧报出终止原因。收尾请求自己失败、或只回了工具调用没给正文时，按原终止原因失败收尾。一轮只收一次尾。

### 8.3 重试与取消

首字节前网络/429/5xx 最多 2 次；流开始后失败不自动重发。取消时终止请求、清定时器、停止工具并保存部分消息。已经收到的完整工具调用逐条补齐结果，区分中断中的调用与尚未执行的调用，下一轮可沿用这段历史。

流中断的那条消息给一颗「继续」：已收到的正文留在历史里当断点，再发一轮要模型从断点接着写，不重放已经跑完的工具调用（它们的结果也在历史里）。没有正文可接的只有「重试」。

回复撞到单次输出上限（`finish_reason=length`）时，以这一发实际发出的输出上限为基线，按同一投影和更新后的校准估算判断剩余窗口，候选取 `min(2 × 已发上限, 可信硬上限, 窗口 − 估算输入 − 安全余量)`，必须严格大于已发值且不到压缩阈值才重发一次。可信硬上限优先用当前端点精确匹配的内置声明；用户手调或接口给过上限时以配置值为界。重发只在这一发提高输出上限，后续工具轮恢复配置值。重发被拒或失败时保留第一次的正文、推理与工具调用配对；再次截断时保留两份里更长的那一份，并提示「回复达到单次输出上限被截断」。截断那一发带的 `tool_calls` 一律不执行：逐条补一条 `status=error` 的结果说明参数可能不完整，模型下一轮自己重发。

### 8.4 持久化时机

用户消息后、assistant 完成/中断后、每个工具结果后、审批创建/决定后、重命名/固定/删除后保存；流式每 2 秒最多一次。

assistant 的终稿在 `AgentLoop::messageAdded` 就写进会话（带 `tool_calls`、状态不再是 streaming），不只靠流式窗口：那个窗口只有一个槽位，下一轮的流式更新会把它盖掉，终稿就落不了盘。已经落盘的非 streaming 消息不会被后来的流式旧稿覆盖。

### 8.5 异步工具

MCP、联网、诊断命令是异步的：引擎先返回 `Status::Pending`，结果通过 `AgentToolSink` 回来，Loop 保持"执行中"继续等，不阻塞 UI、不开嵌套事件循环；取消或换代后迟到的结果丢弃。

同一批里连续的只读/联网读调用并发派发：条件是风险档为 `ReadOnly` / `NetworkRead`、引擎声明 `allowsConcurrentRead()`（在飞状态按 `call.id` 记账）、在飞数没到 4 条、且与在飞或待写回的那几条不同参。下一发是写一类工具、或引擎不声明可并发时就是串行屏障，等在飞的那几条回来再派发。结果按槽位顺序写回历史，乱序回来的先存着；异步结果里要审批的那一发按它自己的槽位弹卡，批完再继续（并卡批准后队列里的其余可合并只读审批自动放行）。引擎没显式声明的一律串行（模组引擎的写任务、二分与暂存目录共用一个单槽）。

`backup.create`、`backup.restore`、`loader.listVersions`、`loader.inspect`、`loader.install` 同样走异步入口（宿主立即返回，结果经回调回主线程）。宿主当场就有答案（缓存命中、已经装过同一版本）时工具照旧同步交回最终结果。

`perf.sample` 也是异步的：调用当场回 `Pending`，引擎自己拿一个 500 毫秒的定时器在主线程上取样（每拍只是几次系统调用，不阻塞界面），采满秒数后经 sink 交回；取消时停表并交回一条 `Cancelled`。同一时间只采一次，上一发没结束时再来一发回 `transaction_conflict`，采样期间 `allowsConcurrentRead()` 为假。

自动审批与完全访问档自动放行的异步修复步骤同样等待完成结果，再绑定事务工作区或推进计划。

### 8.6 任务中心（#130）

`AgentTaskLedger`（`src/controllers/`，由 `AgentController` 持有）把会改实例、要等确认或耗时的工具调用记进任务中心，每次事件都按工作流和 Loop 的现状重推，不另存状态机。

- 不记：只读工具（实例/日志/崩溃/模组清单/设置读/Java/备份列表/修复状态/文件读/skill 加载）、联网、MCP、固定诊断命令。
- 开始就记：`instance.integrity`、`mods.verifyFiles`（Integrity）、`backup.create/restore`（Backup）、`mods.installFix`（Download）、`mods.analyzeCompatibility`、`instance.testLaunch`、`mods.bisect`（Other；测试启动不记成 Launch）。
- 弹确认才记：`fs.write`、`mods.setEnabled`、`mods.remove`、`settings.set`。权限档自动放行不弹确认时，不另记。
- 计划任务：`workflow.submitPlan` 获批时建「智能体修复计划：实例」，详情是目标，步骤是计划步骤（理由截 60 字，空理由用工具名）；计划内的步骤（含自动放行的）只推进这一项，不另记。同一回合 `workflow.amendPlan` 或新的 `workflow.submitPlan` 获批时在原行上替换步骤、详情回到计划目标，任务号（TaskId）不变，不新建一行。计划卡被拒：已有的那一行收成「计划已作废。」，首次提交被拒时本来就没有行。
- 状态：等确认 → 等待用户「等待确认」；执行 → 进行中；某一步失败 → 整行不立即终态，当前步骤标失败并保留该步原因、行继续；回合 `Completed` 或 `turnFailed` 时若工作流仍为 `Failed` → 才把这一行判失败一次，`turnFailed` 的回合错误一并计入，`errorSummary` 汇总本任务全部失败原因（同一句只记一次）；失败之后没改计划、改走 `workflow.reportBlocked` → `workflow.finish`（`status` = `needs_user`）收尾的，这一行不算成功，仍判失败并保留全部原因；改计划获批清掉「未恢复失败」，那之后做完才算成功；只上报受阻、回合就结束 → 等待用户「等待在会话中继续」；拒绝某一步 → 已取消「已拒绝第 N 步，计划未继续。」；拒绝快写 → 已取消「已拒绝，未修改任何内容。」；停止 → 已取消；离开智能体页或在 HUD 与完整界面之间切换不打断正在运行的回合；`workflow.finish` → 已完成；换会话 → 已取消「计划已作废。」。
- 任务中心「取消」：停掉当前回复；计划任务另把工作流标为失败（「已在任务中心取消。」）。`repair.finish` 只在**提交真正写回实例文件**的那一段不能取消（引擎的 `committing()` 现答）；停在审批卡上、回滚、验证与建工作区期间都能取消，提交期间点「停止」与删会话会被拒绝并说明原因。不回滚未提交的修复事务，详情写「修复事务未提交，原实例未改动。」。
- 「查看会话」：切到智能体页并打开发起它的会话；会话已删除时提示「会话不存在」。任务号 → 会话号只记在内存里，重启后历史任务不带这颗按钮。
- 失败任务的「更多…」菜单里可选「转到智能体」。本次运行中发起任务的会话仍在时，直接回到那条会话。会话已删除、任务没有关联会话或启动器已重启时，直接切到智能体页。
- `instance.repairCore` 不另记：和实例页「补全文件」走同一条忙态（任务中心「校验并补全 实例」、实例标为占用），结束不弹「检查完成」框，结果由工具卡说明。
- `play.install` 不另记：安装本身是下载队列里的普通任务。

## 9. 工具

### 9.1 工具接口

每个工具声明名称、风险等级、JSON Schema、超时与幂等性；未声明风险按 `ExternalMcp` 逐次审批；参数校验失败不执行；实例由会话锁定提供，参数里没有实例 id；`additionalProperties=false`。注册表里登记的每个工具都必须有引擎 `handles()` 认（验证工程逐条钉住）：登记了却没实现的名字会随 schema 下发给模型，模型看得见却调不动。

`AgentToolSpec` 的 `displayName` 是用户可见的（工具卡标题、审批卡标题、命令摘要），一律按界面语言翻译；`description` 只发给模型（`tools[].function.description`），统一用源语言中文、不跟随界面语言 —— 同一份工具列表只有一个语言，不会半中半英。工具卡标题用 `displayName`（`AgentController::toolCardTitle()` 查注册表），MCP 等未登记的外部工具保留原名。

### 9.1.1 工具可用性与会话类型

每个内置工具在 `AgentToolRegistry::scopeOf()` 的登记表里写明作用域，新增工具必须登记；`toolsWithoutScope()` 由验证工程钉住，漏登记即失败。

| 作用域 | 工具 | 服务端会话（只锁了服务端） |
| --- | --- | --- |
| `Session` | `artifact.*`、`workflow.*`、`skill.load`、`instance.list`、`settings.*`、`java.*`、`memory.suggest`、`backup.list`、`resources.search`、`web.*`、`command.diagnose`、`play.*` | 下发 |
| `InstanceOrServer` | `logs.tail` / `logs.search` / `logs.readRange`、`crash.list`、`crash.readFull`、`diagnostics.crash`、`diagnostics.crashSnapshot` | 下发 |
| `Instance` | `fs.*`、`instance.*`、`mods.*`、`loader.*`、`repair.*`、`upgrade.*`、`backup.create` / `backup.restore`、`resources.install`、`launcher.openPage`、`diagnostics.startup`、`perf.sample` | 不下发 |
| `Server` | `server.overview` | 下发（客户端会话反过来不下发） |

规则三条：服务端会话（工具上下文只有 `serverPath`、没有客户端实例）不下发 `Instance` 工具 —— 那些工具在那里只会回「会话尚未锁定实例」；`Server` 工具反过来只在服务端会话里下发，客户端会话不下发；游戏内提问那一回合（`AgentToolAvailability::inGameTurn`）只下发 `AgentToolRegistry::allowedInGameTurn()` 列的那几样 —— `game.*`、`web.*`、`skill.load`、`workflow.reportBlocked` 与 `perf.sample`（只读，量正在跑的进程），写类、修复、启动、文件与 MCP 一律不下发，`in-game` 手册那句「只答不改」由此从提示词约定变成工具表事实。没锁实例的普通会话不隐藏任何 `Instance` 工具，第一次实例工具调用会锁定主页当前实例；不在登记表里的工具（MCP）按 `Session`，不隐藏（游戏内那一回合除外）。

可用性由 `AgentController::toolAvailability()` 无副作用地现算（只读会话锁，不触发自动锁定）；`inGameTurn` 由 `AgentController` 按回合记：`sendFromGame()` 置位、`proceedSend()` 落到这一轮、回合收尾 / 失败 / 停止 / 从启动器重发时清掉，所以同一会话里游戏内问一句、回到启动器再问一句，两轮的工具表各按各的来。`AgentCompositeToolEngine` 在 `schemas()` 里过滤、在 `invoke()` 里对硬调回 `missing_required_context` 并带 `unavailable: true`（`scope` 写 `instance` 或 `server`，`serverSession` 写当前是哪一种）；每条用户消息的 `modelContext` 按会话类型追加一行 —— 服务端会话写 `Tools not available in this session (server session, no client instance): …` 并点名服务端取证工具，客户端会话写 `Tools not available in this session (client instance, no server attached): …`；都按前缀合并，整组不可用才写成 `fs.*` / `server.*`。

### 9.2 权限档与审批矩阵

审批由全局设置 `Agent/PermissionMode` 控制，分三档：`ask`（逐项确认）、`auto`（自动审批，默认）、`full`（完全访问），在智能体页输入框底部工具条选择。策略判断在 `AgentApprovalPolicy::decide()` 中按以下顺序生效：

1. **硬阻断（三档均拒绝）**：D11 外发硬阻断（凭据与二进制）、`fs.write` 路径带 `..` 越界、计划失败态下的非 `play.*` 写操作、确有活动修复事务或已批准修复计划时不带 `workspaceId` 的直写原实例（`fs.write`/`mods.setEnabled`/`mods.installFix`/`mods.remove`）以及 `backup.restore` / `instance.repairCore`、关闭「允许诊断命令」时的 `command.diagnose`。没有活动事务也没有获批计划时，单步写不再硬拦，按权限档走逐次确认。
2. **底线 6 项（三档均逐次确认，计划批准不覆盖）**：
   - `saves/` 下的 `fs.write`
   - `instance.repairCore`
   - `settings.set` 修改 `java.path`、`args.extraJvm` 或 `launch.wrapper`
   - 外部 MCP 工具（`mcp__*`）
   - `command.diagnose`（开启总开关后）
   - `backup.restore`
3. **已批准计划覆盖**：除底线 6 项外，已批准计划当前这一步（工具名与 `$from` 解析后的整份参数完全一致）的写操作自动放行。
4. **三档审批矩阵**：

| 操作类别 | 代表工具 | 逐项确认（`ask`） | 自动审批（`auto`，默认） | 完全访问（`full`） |
| --- | --- | --- | --- | --- |
| 本地只读与启动已有实例 | `diagnostics.*`、`logs.*`、`instance.context`、`java.list`、`skill.load`、`play.instances`/`gameVersions`/`loaderVersions`、`play.launch` | 自动 | 自动 | 自动 |
| 平台查询 | `resources.search`、`mods.listVersions`/`resolveProject`/`resolveCompatibleSet`、联网 `analyzeCompatibility`/`verifyFiles`、`play.searchModpacks`/`modpackVersions` | 询问（可「本会话允许平台查询」，同一会话同一实例不再逐次） | 自动 | 自动 |
| 事务工作区修改、测试启动、开事务与建备份 | 同事务工作区内的 `fs.write`/`mods.setEnabled`/`mods.remove`/`mods.installFix`/`settings.set`/`instance.testLaunch`/`mods.bisect`、`repair.begin`、`backup.create` | 询问 | 自动 | 自动 |
| 临时隔离的测试启动 | 不带 `workspaceId` 的 `instance.testLaunch`（工具自己新建临时工作区，原实例一个字节不改） | 询问 | 自动（计启动次数） | 自动（计启动次数） |
| 启动器设置与 Java 选择 | 非底线键的 `settings.set`、`java.select` | 询问 | 询问 | 自动（产出「已自动执行」卡） |
| 计划提交与修改 | `workflow.submitPlan`、`workflow.amendPlan` | 询问 | 询问 | 自动 |
| 提交修复与有备份/独立目录的真实写 | 非计划覆盖的 `repair.finish(commit)`、`resources.install`、`play.install`、`loader.install`/`attach`/`rollback` | 询问 | 询问 | 自动（产出「已自动执行」卡） |
| 联网读 | `web.search`、`web.fetch` | 询问（可本会话放行，不分站点）；网址没出现过时单独确认，不给会话放行 | 自动；没出现过的网址不问也不读，记成这一个读取失败，同批其余照读 | 自动 |
| 敏感读取（D11） | 配置文件 `fs.read`、`fs.listNames`、`detail=full` 清单 | 询问 | 自动（脱敏后） | 自动（脱敏后） |
| 底线 6 项 | 见上 | 询问 | 询问 | 询问 |

- **严格外发（D11）与权限档正交**：打开严格外发时，外发类确认在三档都回到逐次确认（含自动审批与完全访问档下的读取、平台查询与联网），平台查询与 `web.*` 的「本会话放行」按钮隐藏且旧放行失效。智能体页输入框底部工具条在严格外发开着时亮一颗「严格外发已开」胶囊（点它直接关掉严格模式），权限档胶囊的悬停说明里也带一句；审批卡上写明逐次确认的原因（`autoSafeReason`），会话日志的 `approval requested … reason=` 同样记这一句。
- **同一批只读调用一张卡**：模型一批 `tool_calls` 里的只读调用（本地只读、平台查询、联网）并成一张卡，卡上写「本批共 N 项只读操作，批准后一并执行」；批准后本批剩下的只读调用直接放行，会话日志逐条记 `approval batch-auto … source=batch-card`。同步派发与异步回来要审批的那一发走同一个出口：异步只读工具同样享受本批批准、卡上也列出后面还能并进来的那几条。卡上的条数按「本批里符合并卡条件的只读调用」算；策略已自动放行的调用不会弹卡，也计在这个数里。严格外发、底线清单与不可批量放行的档位（外部 MCP、真实写入、共享库写入、资源安装）不并卡，卡上也不出这一行。
- **切档重算挂起的审批卡**：在卡还挂着时切权限档或关掉严格外发，当前这张卡按新档位重算一次；新档位允许就直接放行（走与用户点「允许」同一条路），仍需确认就原样留着。
- **「已自动执行」卡与撤销**：在「完全访问」档下，上述自动执行的写/安装操作执行前先落盘备份或快照，并产出一条 `AutoExecutedRecord` 存进会话正文 `autoExecuted`。界面在对应工具卡后渲染只读「已自动执行」卡（HUD 显示时同步给出一行提示），按还原类型提供操作按钮：
  - `BackupRestore`（`repair.finish commit`、`resources.install`）：按钮「还原」，按 `backupId` 恢复写前备份。
  - `LoaderRollback`（`loader.attach`、`loader.rollback`）：按钮「还原」，调 `AgentLoaderTransaction::restore()` 恢复写前实例 json 快照。
  - `DiscardLoaderDir`（`loader.install`）：按钮「撤销安装」，调 `AgentLoaderInstall::discardHalfInstalled()` 清理本次新建的加载器目录。
  - `DeleteInstance`（`play.install`）：按钮「删除此实例」，走启动器现有的删实例流程（含确认对话框以及运行中/安装中/扫描中等忙态拦截）；用户取消确认框时按钮保持可点。
  - 还原成功后按钮变为禁用的「已还原」；失败时在卡片上显示原因。

审批卡片按 `AgentApprovalPolicy::tierOf()` 标明档位键（`local_read` / `platform_query` / `web_source` / `workspace_write` / `external_mcp` / `real_version_write` / `shared_library_write` / `resource_install`）与 `batchForbidden` / `sessionAllowAvailable` / `batchMergeable` 标记：平台查询与 `web.*` 两档支持本会话放行。平台查询卡另起一行写「只发送 SHA-1 / 项目号，不发文件名与路径」。联网卡逐行列出搜索词或网址，去向只写在「外发」一行；网址没出现过时用警示色写明原因。

### 9.2.1 游戏目录只有读权限时向 Windows 要一次授权

游戏目录落在 `Users:(RX)` 这类 ACL 下时，`versions/`、`libraries/`、`assets/` 全都写不进去。这个失败以前在下游被当成“下载失败”，工具回 `network_error`，模型只能猜“磁盘满 / 只读 / 杀软”。

- **判据**：`util/Elevation::probeWrite()` 在目标路径（或它最近已存在的上级）真建一个 `.wtfml-write-probe-*` 目录再删掉，只看 `CreateDirectoryW` 的返回与 `GetLastError()`，分 `Writable` / `Denied` / `Missing` / `Unknown`，不缓存。
- **审批卡先说明**：写游戏目录的工具（`instance.repairCore`、`loader.install` / `attach`、`play.install`）生成审批卡时探一次权限，写不进去就在卡上加一行警示（`elevation` 字段），写明点「允许」后还要过一次 Windows 管理员确认。
- **点「允许」后那一步**（`AgentController::ensureGameRootWritable()`）：先弹一张「需要管理员权限」说明卡，写清是哪个文件夹、会发生什么；用户点「授予」才用 `ShellExecuteEx(runas)` 拉起本程序的管理员副本，由它给该文件夹加一条「当前用户可修改」的继承 ACE（`(OI)(CI)M`），成功后自动放行这张审批卡，工具照常继续（同一次计划不用重跑）。
- **此后一直有效**：授权写进文件夹 ACL，重启启动器、重启游戏都还在；启动器与它拉起的游戏始终是普通权限。
- **兜底**：非 NTFS（exFAT / FAT32 / 网络盘）不能按文件夹授权，说明卡改成「把游戏目录换到本机 NTFS 盘，或关掉启动器后用「以管理员身份运行」重新打开」；不从开启器里提权重启 —— 新进程会撞上当前进程持有的目录锁。
- **自动执行档**：`loader.install` 在「完全访问」下没有审批卡可放行，工具先探权限、不通过就回 `elevation_required`；控制器弹同一张授权卡，拿到权限后等这一轮收尾再自动发一句「已获得管理员写权限，请重试刚才失败的操作。」
- **错误码**：`elevation_required`（不能原地重试、等用户授权）与 `permission_denied`（最终拒绝）分开，工具结果的 `path` 指明要授权的目录；`assets/agent/skills/repair-plan.md` 写明这一码怎么反应。
- **管理员副本**只认 `--fs-grant-acl=<目录> --fs-grant-sid=<SID> --fs-grant-parent=<启动器PID>`，只做「加一条 ACE + 写探针自检」，不建窗口、不碰日志与目录锁，退出码即结果（0 = 成功）；已授权时重跑不会攒出重复 ACE。子进程核对父进程是同一份启动器、SID 等于当前用户，根目录必须是启动器自带或文件夹列表里的游戏根目录，并拒绝盘符根、系统目录和重解析点路径。

限制：UAC 弹窗本身无法自动化测试；用户点「否」或组策略禁用提权时，工具回落到 `needs_user`。

### 9.3 文件工具（7 个，只作用于锁定实例）

| 工具 | 审批 | 关键上限 |
| --- | --- | --- |
| `fs.list` | 自动 | 只回目录元数据（条目/文件/目录/字节/截断），最多 2000 项，**不返回文件名**。`path` 可省略，省略或 `.` / `./` 表示实例根目录；前导 `./` 按同等写法收下，绝对路径与 `..` 照旧拒绝 |
| `fs.listNames` | 逐项确认档每次；自动审批 / 完全访问档自动（严格外发逐次） | 完整文件名，最多 2000 项（默认 2000）。`path` 同上 |
| `fs.read` | 自动（配置/其他文本：逐项确认档每次，自动审批 / 完全访问档自动；严格外发逐次） | 默认 256 KB、最大 1 MB；二进制/凭据拒绝；返回 sha256 + `fileIdentityToken`、`offset`、`bytesRead` 与 `nextOffset`（读完为 `null`）；>16 KB 转模型 artifact。可选 `offset`（字节偏移）与 `tailBytes`（读末尾 1–1048576 字节）互斥，同时给出回 `invalid_arguments`。带 `workspaceId` 时读事务工作区里的副本，两个值都属于副本 —— 改工作区里的已有文件必须走这条路 |
| `fs.write` | 每次 | 只写 `config/**`、`defaultconfigs/**`、`options.txt`，≤1 MB；必须带旧哈希与身份 token；写前备份、原子替换、写后回读。带 `workspaceId` 而身份对不上时提示先用同一个 `workspaceId` 的 `fs.read` 重读副本 |
| `fs.listArchive` | 同 `fs.listNames`（文件名清单那一档） | 只读实例内的 zip/jar：列条目名、大小与是否目录，**不解压**；路径规则与 `fs.read` 完全一致（实例内相对路径、拒绝 `..` 与绝对路径、可带 `workspaceId`）；一页最多 500 条（默认 500），`offset` 续读，超出标 `truncated` 并给 `nextOffset`；条目数超过 20000 的包拒读 |
| `fs.readArchiveEntry` | 同 `fs.read`（按条目路径判外发档） | 读归档里**一个**文本条目：默认 256 KB、上限 256 KB，`offset` 续读；条目名拒绝绝对路径、盘符与 `..`；二进制与凭据条目拒读；单条目解压后超过 32 MB、压缩比超过 200 的条目拒读（归档炸弹防护）；超 16 KB 的正文落模型可读 artifact |
| `artifact.read` | 自动，严格外发模式逐次确认 | 每次重新脱敏。聊天请求按当前工具结果预算限制页长。返回 `nextOffset` 供续读。本地原始存档不可读 |

六个 `fs.*` 共用同一个解析入口（`AgentFileTools::resolveInstancePath()`）：先剥模型多写的 `versions/<实例名>/` 前缀（#290），再按实例根做句柄级校验。根**只有一处**：锁定实例目录，不是游戏目录，所以 `versions`（游戏目录那一层）不在这些工具的范围里。路径类失败一律带上「解析到的相对路径 + 相对的是哪个实例目录」，`versions` 开头的路径额外说明实例根用 `.`；这条说法由 `AgentFileToolEngine::pathProblem()` 一处生成，六个工具不各写一套（#303）。归档两个工具多一道凭据文件拒读，条目名另按归档内的相对路径再判一次外发档位。

路径校验是字符串拒绝（绝对路径、`..`、盘符、UNC、ADS、保留名、尾点/空格）+ Win32 句柄级最终路径/文件 ID/reparse 核对；受保护目录（`versions/libraries/assets/java/servers`）原始写一律拒绝。模型把路径写成启动器视角的 `versions/<实例名>/…` 时剥掉这一层前缀（工具的根就是实例目录本身，照原样拼会得到两层）；只认根目录自己的名字，别的 `versions/` 照旧；根路径带尾分隔符（`D:/game/versions/atm10/`）与 Windows 上大小写不同（`versions/ATM10/…`）都照剥。

报错只说结论，不回显主机路径：目标不存在回 `路径不存在…` 并标 `errorCode: not_found`，权限/占用回 `permission_denied`，写法本身不合法回 `invalid_arguments`。盘符与绝对路径不进模型上下文。路径落在 `versions/` 下面且是 `not_found` 时补一句「根就是当前锁定实例目录（`versions/<实例名>/`），不需要也不能再从 `versions/` 往上访问」。

### 9.4 启动器工具（34 个；除 §9.4.10 的两个操作报告工具外，均经 `AgentLauncherHost` / `AgentModHost` / `AgentLaunchHost`）

分两部分：基础表（下面两张表）+ Stage 5 的六个专节——§9.4.2 测试启动、§9.4.3 修复事务、§9.4.4 崩溃快照与日志检索、§9.4.5 模组兼容与文件修复、§9.4.6 依赖感知二分、§9.4.7 事务工作区自动授权（D12）。另外 §9.4.8 是加载器、§9.4.9 是 7 个 `play.*` 工具（经 `AgentPlayHost`）、§9.4.10 是 2 个操作报告工具（不经宿主，直接读启动器数据目录）。

只读自动：

| 工具 | 关键上限 / 行为 |
| --- | --- |
| `instance.list` | 默认只给总数；`detail=full` 列名称/版本/加载器并逐次确认 |
| `instance.context` | 锁定实例元数据；未锁定回 `needsInstanceLock`。`running` 是游戏进程此刻真的在跑（`LauncherManager::isVersionRunning()`），`installing` 是这个实例正被复制/安装/还原，两格分开给；`memorySource` 区分 `auto_live_estimate` / `manual`，`autoMemory=true` 时另附 `memoryNote` 说明 `xmxMb` / `xmsMb` 按当前可用物理内存实时估算、跨调用波动属正常现象 |
| `diagnostics.startup` | `StartupDiagnosis::analyze()` + 字段投影；空结论报错。加载器 profile 缺声明/缺文件时增加 `startup-profile` 问题 finding |
| `diagnostics.crash` | 最近异常退出事实 + 规则提示；正常退出报错。退出码带 `exitCodeKnown`：已知时照常写退出码，未知时不写成「退出码 0」 |
| `logs.tail` | ≤500 行（默认 120），读盘 ≤256 KB；`source` 选日志来源键（默认 `auto`，顺序 `instance` → `instance-debug` → `shared` → `launcher`），结果带 `resolvedSource` 与 `availableSources`；路径换 `<path>`；另带 `failureSummary` / `failureSignals`（致命）与 `nonFatalSignals`（authlib 401/403、DNS 与连接超时、模组更新检查失败、`Can't ping` 这类环境噪音），与崩溃快照、验证结果同一份分类 |
| `crash.list` | 实例 `crash-reports/` 优先 + 数据根兜底，同名去重，≤20 份；每份读头 8 KB；`detail=full` 要确认 |
| `diagnostics.crashSnapshot` | 解析最新一份崩溃报告（或日志尾）：环境、崩溃阶段、异常链（`crash.causeChain` 只给类型名，`crash.causes` 另给每一条的消息）、关键栈帧（`crash.stackFrames`，前 12 帧非 JVM 的 `包.类.方法`，不带文件名与行号）、模组嫌疑（`suspects[].fileName` 给出 JAR 文件名）、`mixinOwners`（配置名 → `{modId, fileName}`）、已查得的实例事实 `instance`（内存、模组数、Java 需求；读不到时不给这个键）、命中规则、建议验证；报告 8 MB、输出 16 KB、10 s 预算；额外给 `signature`（结构字段拼的症状键，可直接喂给 `repair.begin`）与 `priorCases`（开启病例库时同签名的历史动作按本地成功率排前 3 条）。始终带 `staleCrashReport` / `staleReasons` / `sourceModifiedAt`，以及 `reportInstanceId`（报告所属实例的 id：只认 `versions/<id>` 这一段 —— `--gameDir` 那条路径的末两段，或正文里后面紧跟路径分隔符、引号、文本结束的 `versions/<id>`；只给这一段，不给盘上路径；报告顺带提到别的实例时仍报锁定实例的 id；读不到为空）、`matchesLockedInstance` 与 `reportAgeHours`（报告修改时间距今的小时数，一位小数；拿不到时间时为 `null`）；认不出报告属于哪个实例时 `reportInstanceId` 为空、`matchesLockedInstance` 保持 true、不清空嫌疑 —— `--gameDir` 后面不是 `…/versions/<id>`（Java 8 的 ASCII 别名指向 `versions/.wtfml/cache/ascii/<哈希>/game`）、线索落在启动器内部目录 `versions/.wtfml/…`、正文里的 id 被空格截断（实例名允许带空格）这三种都算认不出；最近一次启动晚于报告或报告 `--gameDir` 不属于当前实例时标陈旧，并给 `latestLaunch {startedAt, exitCode, exitCodeKnown, logSource, summary, failureSignals, nonFatalSignals}` 与 `suggestedAction: check_latest_launch_log`（没有启动记录时照样给，`startedAt` 为 `null`、`exitCodeKnown=false`；启动记录、最新日志与退出事实都拿不到时不给 `latestLaunch`，也不给这条 `suggestedAction`）；`matchesLockedInstance=false` 时 `suspects` 与 `recommendedTests` 一律清空，另给 `nextTools: [logs.tail, instance.testLaunch]`；`latestLaunch` 的信号与 `logs.tail` 共用同一份致命/非致命分类，authlib 401 这类环境噪音不再混进 `failureSignals`；陈旧且读得到最新启动日志时，解析源就是这一份日志：环境、异常、异常链、栈帧、失败区、mixin 配置、模组清单、嫌疑与版本、规则命中与 Fabric 解析全部按它算，Mixin 归属扫描也按它点名的配置走；旧报告只留 `source` / `reportId` / `sourceModifiedAt` 这些出处字段。回落日志尾（`game-log` / `server-log`）时失败锚点按行头级别分档，取最后一条最高严重度的（`FATAL` / 未捕获异常 / 致命异常类型 / `ERROR`），`INFO` 与无害 `WARN` 只做兜底，authlib / Realms / 网络 / 更新检查这类环境噪音不参与；崩溃报告本身仍取第一处异常行。`fabricResolution` 只在解析到 Fabric 依赖解析失败时出现。`environment.loaderVersion` 只取数字段（`0.19.5`，不带尾部点）；结构化识别到 Fabric 依赖解析失败时 `primaryRule` 兜底为 `FABRIC_MOD_RESOLUTION`。命中 `LOADER_LIBRARIES_MISSING` 时 `crash.missingPaths` 只放归一化后的相对路径/库坐标 |
| `fabricResolution`（快照内的一段） | Fabric 依赖求解失败的**结构化解析**：`Immediate reason` / `Reason` 里每条 `HARD_DEP` / `NEG_HARD_DEP` 拆成 `{relation, modId, version, constraintKind(depends/breaks), targetId, targetConstraint}`，`Fix:` 拆成 `{action(add/remove/replace), target}`。命中时 `phase` 直接是 `mod_initialization`、`matchedRules` 带 `FABRIC_MOD_RESOLUTION`、嫌疑与"要补哪个"都从这一段来 |
| `logs.search` | 字面量（大小写不敏感），带行号与前后文；≤200 条，结果 ≤24 KB 字符，扫描 6 s 预算；路径换 `<path>`。`maxChars`（1000–24000，默认 24000）是正文预算，超出后剩下的命中只计数；`countOnly=true` 只回 `totalMatches`，不返回正文与上下文。`source` 只收日志来源键（`auto`/`instance`/`instance-debug`/`shared`/`launcher`），不是文件路径；`source=auto`（或缺省）按来源顺序搜索所有可用源，首个有命中的源作为 `resolvedSource`，`data.searchedSources` 列出扫过的键、命中数、返回数与截断标记；全 0 命中时仍返回首个源的结果并保留完整 `searchedSources`。显式来源不存在时报 `not_found` 并列出可用键。参数别名：`limit` → `maxMatches`（只读工具直接接受，结果的 `data.argumentNotes` 记一笔） |
| `logs.readRange` | 行号从 1 开始，默认 50 行，单页最多 500 行；`maxChars` 是本次调用的总字符预算，默认 16000、上限 256 KB（`AgentLogIndex::maxCharsLimit()`）；超长行只返回前 `maxChars` 个字符（受单行 4000 字符上限约束）并标 `truncatedLine: true`，`nextStartLine` 前进到下一行。续页将 `resolvedSource` 和 `nextStartLine` 用作 `source` 和 `startLine`。结果带 `availableSources`、`truncatedBy`（`char_budget` / `line_count` / `eof`）与 `suggestedNext {startLine, lineCount, maxChars}`（还有下一页时给出，字符预算卡住的那一页把预算翻四倍）；`nextStartLine` 与 `suggestedNext` 为 `null` 表示无下一页，可用 `indexComplete` 区分全文末尾与索引上限。每页都执行脱敏，是否需要确认由外发策略决定。参数别名：`lines` → `lineCount`（只读工具直接接受，结果的 `data.argumentNotes` 记一笔） |
| `crash.readFull` | 读整份报告（≤8 MB）；只回分段目录与每段摘要，原文脱敏后进 artifact；输出 ≤24 KB |
| `mods.analyzeCompatibility` | 读每个 JAR 的本地声明对照实例：加载器不匹配、版本不兼容、缺前置、重复、损坏（可选/软依赖与错误加载器的内部 id 不计入缺前置，平台没问成时不逐文件报未知）；`offline=false` 时经确认后把 SHA-1 发给 Modrinth 补平台结论。`issues` 按严重度排序去重后只回前 20 条，同时给 `issueTotal`（去重后总数）与 `nextOffset`（还有下一页时为 20，否则 `null`），其余用 `mods.listIssues` 翻页取。完整文件清单写入逐项成行的标准 JSON 数组 artifact（`filesArtifactId`，兼容 JSON 解析并便于 `artifact.search` 按行检索），每条带 `enabled` 与 `declaredVersion`（JAR 里声明的版本号，文件名里的版本号经常是旧的），顶层另给 `enabledCount` / `disabledCount`，禁用文件不参与依赖判定（重复 mod 只算 `warning`）。真有依赖解不开时才读声明里的嵌套 JAR（`jars[].file`）：整批只起一个进程、嵌套条目全在内存里开，单个外层包最多 128 个、深度 2，结果按外层 SHA-1 缓存（缓存 schema 2，旧的那份只解前 8 个、一律作废）。版本区间按声明条目的语法判，三套语法共用 `ModVersionDeclaration` 一份比较器：`mods.toml` / `neoforge.mods.toml` 走 Maven（裸版本号是「推荐版本」，不限制版本，只有 `[a,b]` 这种集合才限制），Fabric / Quilt 走 Fabric 扩展 semver（含尾部 `-` 的空预发布下界，`^` 不看零主版本例外），其余走 semver 习惯；构建元数据（`+…`）按 SemVer §10 不参与优先级，`6.3.3+72073ef09e` 满足 `>=6.3.3`；预发布低于同数字段的正式版，边界比不出大小时仍保守判未知，不当成不兼容。平台要求的必需前置按项目号对已装清单，项目号对不上时再按那个项目可能对应的 mod id（slug 与标题归一化）对一遍**已启用文件提供的 id**（自己的 + `provides` + 嵌套 JAR），对得上就算已满足；停用文件提供的 id 不算 |
| `mods.verifyFiles` | 逐个检查 `mods/` 下 JAR 的 zip 结构、大小、SHA-1；`platform=true` 时经同一份确认按哈希找回候选 |
| `perf.sample` | 对会话锁定实例**正在运行**的游戏进程连续取样：`seconds` 1–60（默认 10），每 500 毫秒一拍。回 `cpu {samples, avgPercent, maxPercent, minPercent}`（进程占用的处理器时间按全部逻辑核归一）、`gpu {supported, samples, avgPercent, maxPercent, minPercent, engines[]}`（PDH `\GPU Engine(*)\Utilization Percentage` 按进程号筛出这个进程自己的那些条目，取各引擎的最大值 —— 各引擎相加会超过 100%）、`memory {workingSetAvgBytes, workingSetMaxBytes, privateMaxBytes}`、`series[]`（按秒取平均，最多 60 格）与一条证据。读不到显卡计数时 `gpu.supported=false`、处理器与内存照旧给；游戏没在运行回 `not_found`；打不开进程按 `permission_denied` / `not_found` 回。进程号与本机路径不进结果。量不出帧数：帧数要玩家在游戏里读 |
| `server.overview` | 只在服务端会话里可用（客户端会话不下发）。三块事实：启动器记的那一份（端类型与是否已确认、装好没有、游戏/加载器版本、构建号、端口、EULA、Java 是否指定/自动、内存 MB 与自动/跟随全局、是否崩溃后自动重启；JVM 参数与备注里的本机路径换成 `<path>`）、盘上 `server.properties` 里与性能相关的 11 个键（`view-distance`、`simulation-distance`、`max-players`、`network-compression-threshold`、`max-tick-time`、`sync-chunk-writes`、`spawn-protection`、`online-mode`、`allow-flight`、`gamemode`、`difficulty`）与其余键的个数、`mods/` 与 `plugins/` 的 `.jar` 与 `.jar.disabled` 个数，以及 `logs/latest.log` 末尾 4 MB 里 `Can't keep up` 的次数与最后一次落后的毫秒/刻数与时刻。密码、种子、目录名与本机路径都不进结果；三块事实各带一条证据 |
| `instance.integrity` | 8 秒预算，超时回部分结果并带 `truncated: true`（`checked` 只数真正核对过的那些，摘要写明「超过时间预算，只核对了前 N 个文件」）；只给分组计数；额外返回 `profile {ok, unknown, issues[]}`，摘要写出缺声明/缺文件数量；`profile.unknown=true` 且 `ok=true`（这一趟推不出可核对的坐标）时额外给 `profileNote`，说明 `ok` 只表示没发现问题、不表示核对过 |
| `instance.classpath` | 只读：检查这个实例启动时真正会放进 classpath 的条目（客户端 jar / 库 / 兄弟 jar），给 `missing`（不在盘上的相对路径）、`missingCount`、`checked` 与按类别汇总的 `kindCounts`；默认 `detail=summary` 在 `missingCount == 0` 时省略 `entries` 并置 `entriesOmitted: true`，有缺失或显式传 `detail=full` 时返回逐条 `entries`（`kind` / `label` / `exists`）。判据与启动同源（`LauncherManager::classpathEntries()`，库走 `LibraryRules::libraryAllowed` + `artifactFor().hasPath()`，含只有 `name`、没有下载地址的那一类）；路径一律相对游戏根，不给盘符。宿主不支持时回 `unsupported_operation` |
| `mods.list` | 默认给启用/停用数；`detail=full` 列文件名并逐次确认，≤2000 |
| `settings.get` | 读取全局设置白名单中的非路径字段（`java.path` 只写不读）。查看锁定实例的实际分配用 `instance.context` |
| `java.list` / `memory.suggest` | 主版本列表（不接收任何参数，结果 `details: [{major, available, autoSelected}]`）/ 推荐 Xmx、Xms |
| `backup.list` | 智能体备份（新格式 + 旧库）+ 启动器 zip（zip 只列，`restorable=false`），带 `instanceId`，zip ≤200 条 |
| `upgrade.inspect` | 候选目标 + 兼容性结论，≤40 个目标。默认每个目标只回 `id` / `gameVersion` / `loaderName` / `compatibility`（代码）；`detail=full` 或点名 `targetId` 时才给 `compatibilityText`（`targetId` 只回那一个目标，找不到回 `not_found`）；`compatibilityText` 用的是向导的默认说法（每个在平台上有目标发行版的模组默认替换为平台适配版），`executionPath` 指向 `upgrade.preflight` |

写 / 高风险（逐次审批）：

| 工具 | 关键上限 / 行为 |
| --- | --- |
| `java.select` | 只接受 `java.list` 里存在的主版本（未知主版本回 `invalid_arguments`），写启动器设置并走审批；返回 `{selected, ok}`，不返回本机路径 |
| `settings.set` | 白名单键：`memory.auto/xmx/xms`、`java.autoSelect`、`java.path`、`args.extraJvm`、`launch.wrapper`、`launch.afterLaunch/showGameLog/processPriority`；审批卡写旧值→新值；Xmx 512–65536、Xms 256–65536；带 `workspaceId` 时宿主读不到该键当前值就当场拒（`unsupported_operation`），不发审批卡 |
| `mods.setEnabled` | 工作区内启用时去掉整个 `.disabled`，停用时加上 `.disabled`，并校验目标后缀为对应的 `.jar` 或 `.jar.disabled`。已经是目标状态时回 `Ok` + `noop=true`；目标名已存在时拒绝覆盖。带 `workspaceId` 时该工作区必须属于一个活动事务，否则回 `transaction_conflict`（不回指向文件名的 `not_found`） |
| `mods.remove` | 只删**事务工作区**里的一个 `.jar` / `.jar.disabled`（`workspaceId` 必填，不带就 `invalid_arguments`）；工作区必须属于活动事务，否则 `transaction_conflict`。删除进 `repair.diff`（`deleted`），提交时由事务先备份再删源文件，回滚即丢弃工作区。找不到文件回 `not_found`，不弹卡 |
| `backup.create` | 范围 config/mods/options/servers；流式拷贝，范围内的文件全部列入；单次 ≤512 MB 在计划阶段就判（加空间预检，超出整次失败、不出确认卡）；读不到的文件列进 `skipped`；确认卡的文件清单最多列 50 个，超出用总数带过，不再静默略过；写进 `versions/.wtfml/cache/backups/files` |
| `backup.restore` | 只恢复会话锁定实例的智能体备份（别的实例、启动器 zip 直接拒绝）；实例忙或有活动修复事务时拒绝；恢复前先做备份，失败回滚；修复备份会删掉修复新增的文件（只删内容没变过的，修复后又被改过的保留并在结果里列出）、把启动设置改回旧值（修复后被玩家改过的那几项不动）；路径越界/绝对路径/链接拒绝 |
| `mods.installFix` | 参数 `projectId`/`versionId`/`expectedSha1`/`source`/`replace`；`source` 取 `modrinth`（默认）/ `curseforge`，自动依赖沿用同源。先在暂存目录下载并校验大小与 SHA-1，全部通过才写进事务工作区；可补齐版本声明的必需前置；没有活动事务时拒绝。按目标 JAR 声明的 mod id 与工作区 `.jar` / `.jar.disabled` 比对：同 mod id 的旧文件自动进入 `replaced` 并删除，目标文件名同哈希时计入 `skippedExisting`、结果 `alreadyInstalled=true`，不覆盖不报错。`replace` 列出装完要删的旧文件名（最多 20 个，只能是 `mods/` 下的 `.jar` / `.jar.disabled`，带路径分隔符的在校验期就 `invalid_arguments`）：刚装上的那份与工作区里没有的那几条跳过并记进 `replaceSkipped`；旧文件移动、复制、校验或落盘失败时，先移除本批新文件，再恢复先前已移动的旧文件。恢复未完成时保留尚未还原的旧文件并提示回滚事务。自动补的必需前置不覆盖**本事务已经改过**的同 mod id 文件（事务把 mods 纳入基线，且该文件不在基线里或与基线哈希不同）：那份文件保留，自动前置记进 `skippedDependencies`（`fileName` + `keptFileName`），不写进工作区也不进 `replaced`；基线读不到、或事务没把 mods 纳入范围时按原行为替换 |
| `instance.repairCore` | 复用 `VersionManager::repairVersionFiles()` 重下客户端 jar、库和资源索引；每次审批；事务活动期间拒绝。结果带 `changedFiles[]` 与 `profile`；没有文件变化时不写「修复完成」，profile 有缺失时摘要提示 `loader.install` / `loader.attach`，`data.nextStep` 一并给出 |
| `mods.listVersions` | 平台查询（`自动审批`/`完全访问` 自动，`逐项确认` 或严格外发下确认） | 参数加可选 `source`（`modrinth` 默认 / `curseforge`，缓存按来源分开）、可选 `gameVersion` 与 `loader`（`fabric` / `forge` / `neoforge` / `quilt`；缺省才用实例当前值，升级与预检时传目标版本，本地再按目标筛一遍，缓存键带目标）；结果回显 `source`。列出项目在指定 Minecraft/加载器下的可用版本（平台查询没能开始时**照实回宿主写下的原因**：版本认不出、来源矛盾、缺项目号；宿主没写原因才回「无法开始查询版本列表。」）。每条只留挑版本要用的六格：`versionId` / 版本号 / 支持的游戏版本（前 3 个）/ 加载器 / `datePublished` / 主文件 `sha1`；文件清单与依赖清单不进结果（传 `includeDependencies=true` 时额外带 `fileName`、`requiredDependencies`，若有带精确 `versionId` 的必需前置则另附 `pinnedDependencies`）。**不返回下载地址** —— 地址只在 `installFix` 里本地解析。带过滤与分页：`versionType`（release / beta / alpha）筛发布状态，`offset`（或上一页的 `nextCursor`）翻页，排序是"稳定版优先 → 版本号降序"，`limit` 默认 10、只影响一页多少条而不是总量；结果里同时给 `total` 与 `filtered` |
| `mods.resolveProject` | 平台查询（同上） | 参数加可选 `source`，结果回显 `source`；哈希认领仍只走 Modrinth。把本地模组解析成平台项目号：按 `modId` 或 `fileName` 在 `mods/` 里找到那一个 jar，算 SHA-1，再让 Modrinth 按哈希认领。**不按名字猜**；本地找不到、哈希算不出、平台没认出，分别回 `not_found` / `integrity_failure` / `not_found`，不编项目号；Modrinth 未认领时附 `platformHint: modrinth_not_found` 并提示用 `resources.search` 找 `source=curseforge` 项目号，显式 `source=curseforge` 回 `platformHint: use_resources_search`。认领成功给 `projectId` / `versionId` / `versionNumber` / `matchedBy=sha1` / `matchedVia`（`declared` 顶层 modId、`embedded` 嵌套 JAR、`provided` 声明的别名）与该文件的 `enabled`；同 mod id 还有别的启用文件时全部列进 `duplicateFiles`。按 `modId` 认时**跳过已禁用文件**（它不加载，拿它的哈希认领会让模型以为那个版本装着）；只剩禁用文件时回 `not_found` + `disabledOnly=true`，不发平台请求。点名 `fileName` 时不跳 |
| `mods.projectInfo` | 平台查询（同上） | 按项目号查平台项目：`projectIds`（1–20 个）+ 可选 `source`；回 `projects[]`（`projectId` / `title` / `slug` / `description` / `loaders` / `gameVersions` / `source`）与 `notFound[]`（平台不认的项目号）。报告里只出现项目号时用它认出是哪个模组；只发项目号，不读实例盘、不下载 |
| `upgrade.preflight` | 平台查询（同上） | 只读预检：可传 `upgrade.inspect` 本地目标 `targetId`，或直接传 `gameVersion` 与可选 `loader` / `loaderVersion` 预检原地升级（省略 `loader` 沿用锁定实例加载器）。原版目标直接跳过平台查询，若仍有已启用模组则全部标 `incompatible` 并给出 `disable` / `pick_loader_target`。其余目标用与执行同一套 `Presets::planModInstall()` 算出每个模组的替换发行版与依赖闭包（跨平台同名或仅 `+`/`-` 差异且未被精确锁死的前置让位于显式主模组；真正内容不同的同名碰撞在计划阶段即标 `incompatible` 并点名先占方），回 `solvable` / `summary` / `mods[]` / `dependencies[]`（带 `requiredBy`）/ `unresolved[]`（带 `kind`、原因与 `options`）/ `unidentified[]` / `disabled[]` / `conflicts[]` / `notes[]`；不下载、不写盘，平台查询只发模组文件的 SHA-1。行里带 `pinnedVersionId` / `pinnedBy` 的，是被父发行版的精确前置要求锁在这一版（可能不是平台最新版），`notes[]` 里同时点名到锁的来源；升级向导的预览按这份结果回写并锁定，智能体不再让玩家去挑版本；行里非空时另带 `details[]` 说明跨平台去重合并或锁定依据。工具侧不与同批其他预检并发，宿主按 4 路有界并发与 45 秒总预算执行并支持取消传递。本地目标不存在回 `not_found` |
| `mods.resolveCompatibleSet` | 平台查询（同上） | 兼容版本集求解：`targets[{projectId, modId, source?}]` + 顶层可选 `source` + 可选 `gameVersion` / `loader`（缺省才用实例当前值；给了就按目标版本问平台并求解，结果回显 `gameVersion` / `loader`）+ `keep[]` + `allowDisable`，结果回显 `source` 并带 `installedConstraintsChecked`（有读不动的声明时 `false` + `coverageNotes[]`）。逐个目标拉候选版本，再在本地做确定性的回溯求解（`depends` / `breaks` / 嵌套 `provides` / 游戏版本 / 加载器），并检查**已装模组声明的必需依赖**（缺失前置有候选时生成 `install`，无候选时如实进 `unsatisfiedConstraints`；`changes[]` 带 `source`）。候选声明的 `depends` / `breaks` 是平台**项目号**，已装模组按 mod id 与 `provides` 登记，所以求解前先按 `targets` 与候选自身的 `projectId`/`modId` 把项目号换成 mod id；换不出来的记进 `unknownMapping[]`，按"不认识"处理，**不判缺前置**。返回 `solved` / `changes[]`（keep / enable / disable / upgrade / downgrade / install）/ `selectedVersions` / `disabledMods` / `unsatisfiedConstraints[]` / `unknownMapping[]` / `explanation` / `verificationRequired`。代价按"禁用 100 > 换版本 10 > 新装 1"排，所以先少禁用再少改；无解或搜索被上限截断时如实说，不猜版本号（`errorCode` 分别是 `no_solution` / `timeout`）。`ignoreInstalledViolations=true` 时，已装模组之间原本就不满足、且候选里补不上的约束不参与判定，原样列进 `ignoredConstraints[]`（方案没有修好它们），原本满足的约束仍逐条核对。只靠 `provides` / 嵌套 JAR 提供 id 的文件（读不出顶层 mod id 的库 JAR）也算提供方，别名带版本号时同样参与区间判定；同一 id 由多个已装文件提供时逐个判，只要有一个提供方的版本满足就当满足（`breaks` 反过来：任一提供方命中就算冲突）。区间语法跟声明条目走（`mods.toml` 走 Maven，Fabric / Quilt 走 Fabric 扩展 semver），与兼容性分析、依赖图共用同一份比较器。禁用把该模组从求解世界里拿掉（它自己的 id 与 `provides` 别名一并撤掉），换版本是**替换**而不是追加旧版本；被禁用的模组不进 `selectedVersions`，它自己声明的依赖也不再核对；候选声明与之冲突、又没有候选可换的已装模组也在可禁用范围内（`allowDisable=true` 时）。只读：不装、不改盘 |
| `mods.dependencyGraph` | 自动（本地声明） | 按需取依赖图：节点 = 文件提供的 id（自己的 + `provides` + 嵌套 JAR），边带语义（`depends` / `breaks` / `provides` / `nested`）、声明原文的版本区间与本地判定（`yes`/`no`/`unknown`）；模组间 `depends` 边的 `satisfied` 同时判存在、启用与版本区间，`source` 写声明条目加点名的前置（`<条目> / dependency <id>`），区间语法跟声明条目走（`mods.toml` 走 Maven）。`breaks` 边与 `depends` 同一极性：`satisfied=no` 表示声明的冲突真的成立（目标在盘上、启用且版本落在区间内；`breaks.minecraft` 比实例版本），`yes` 表示不成立（目标没装、全停用或版本不在区间内），`unknown` 表示判不了；模组之间的 `breaks` 来自声明的 `breaks` 对象 / 数组，嵌套 JAR 的也算。可传 `modIds` + `depth` 取子图。`detail` 默认 `summary`，回 `nodes` / `edges` / `subgraphNodes` / `subgraphEdges` 计数、`unsatisfiedConstraints`（最多 20 条）与 `missing`；超过内联上限时把完整图以逐项成行的标准 JSON 写入 `artifactId` / `fullArtifactId`（兼容 JSON 解析并便于 `artifact.search` 按行检索）。`detail=full` 回完整节点与边表，超限同样转 artifact。`graphRef` 绑清单指纹（文件名 + 大小 + 启用状态），清单变了旧图作废并被拒。`mods.analyzeCompatibility` 只回 `graphRef` / `graphHash` / 节点边数 |
| `mods.listIssues` | 自动（缓存 + 现算清单指纹，不解析 jar、不联网） | 按 `graphRef` 分页取 `mods.analyzeCompatibility` 的问题列表：`offset` 传上一页的 `nextOffset`（默认 0），`limit` 1–50（默认 20）；回 `issues` 那一页、`issueTotal`、`nextOffset`（没有下一页为 `null`）与 `graphRef`。`graphRef` 与当前缓存不符、还没分析过，或模组清单（文件名 + 大小 + 启停状态）与分析时不同时拒绝，要求重新运行 `mods.analyzeCompatibility`。顺序与去重规则见 §9.4.5 |
| `mods.bisect` | 在事务工作区里反复启停模组并启动游戏，做依赖感知 delta debugging；默认 8 次启动（最多 20）、45 分钟；结束后恢复 mods/config/options 基线 |
| `resources.search` | 平台查询（`自动审批`/`完全访问` 自动，`逐项确认` 询问并可本会话放行；严格外发下每次询问） | 按锁定实例的游戏版本与加载器搜模组/资源包/光影（`kind` 只收 `mod` / `resourcepack` / `shader`，`limit` 1–10 默认 5）。不传 `source`（或传 `all`）时 Modrinth 与 CurseForge 两源都搜，按标题归一化去重、保留下载量高者并把另一源写进 `alsoOn`，按下载量降序截到 `limit`；结果带 `searchedSources`，单源失败时仍回另一源并置 `partial: true`、`failedSources`，两源都失败才报 `network_error`。显式 `source` 只搜指定平台。每条只回 `{source, projectId, title, summary, downloads, installed}`，`installed` 只对模组给；**不返回下载地址** |
| `resources.install` | 写（`逐项确认`/`自动审批` 计划外一张卡，计划内由已批准计划覆盖、参数完全一致才放行；`完全访问` 自动执行并生成带「还原」按钮的「已自动执行」卡） | 只装进会话锁定实例；参数 `{kind, projectId, source?, versionId?, installDependencies?}`，不收 `query` 与实例 id。无界面依赖检查前按需反查实例 `mods/`（不依赖用户先打开文件页），反查失败时按本地 JAR 声明（mod id / provides）兜底；仍无法确认时回 `dependency_unverified`，`data` 带 `reason`、`suggestion`（可用 `installDependencies=false` 只装本体或先在文件页核对）与 `unverified`。先解析出计划（类型/版本/前置/下载大小/来源/已存在），放行后按同一份 plan 下载，不再重新挑版本；必需前置一并安装。结果带 `backupId`、`files`、`dependencies`、`skippedFiles`，可用 `backup.restore` 或卡片「还原」撤销。游戏运行中允许安装，结果提示重新启动。**修复事务进行中一律拒绝**（`transaction_conflict`）：这个工具没有 `workspaceId`，装下去就是直写原实例，绕开事务与 `repair.diff`、不能整体回滚；拒绝理由里写清先在事务里用 `mods.installFix` 带 `workspaceId`。出卡前与批准后各判一次（出卡到批准之间事务可能刚开起来），批准后拦下时宿主里那份 plan 一并丢掉。装成功的一步进会话的写入流水（见 §7.3） |

只开页面：`upgrade.openWizard`、`launcher.openPage`（实例设置 / 日志 / 备份 / 完整性）。

#### 9.4.1 诊断结果字段白名单

**实例版本字段分三样写**：`instanceId`（目录名）、`minecraftVersion`（认不出来就是空串，**绝不用 id 兜底**）、`loader{type, version}`。取值顺序：meta 的 `realVersion` → 版本 json 的 `inheritsFrom` 链底 → 该 id 在在线清单里（清单没取到时看形状是否为 `1.21.4` 这种纯版本号）→ 版本 json（含 `inheritsFrom` 链上每一层）自己写的 `clientVersion`（PCL / HMCL 那类把整份 json 合进实例目录的实例只有这一格说得出基于哪个原版；判据与前一档同一套）。合并型实例的目录名 `1.21.1-neoforge-21.1.172` / `1.21.1-ATM10` 不是 Minecraft 版本：横杠后缀只认 `pre<数字>` / `rc<数字>`，这类名字不会被顶成版本号；链上没给出值时 `minecraftVersionSource` 记 `clientversion`，不标成 `inheritsfrom`。

同一个对象里还带 `minecraftVersionSource`（`meta` / `inheritsfrom` / `manifest` / `clientversion` / `empty`）与可选的 `versionConflicts`（`{"meta":"26.2","inheritsfrom":"26.1"}`）。前面几档取值不一致时不再静默取第一档：这两个字段让调用方看见矛盾并决定报错；`mods.listVersions` / `mods.installFix` / `loader.inspect` 遇到冲突或版本为空直接回一句明确原因，不带着推错的版本去问平台。这句原因经宿主的 `problem` 出参一路原样回到模型（工具结果的 `summary` 与 `error.message`），不被换成一句笼统的「无法开始」。Minecraft 版本认不出来时兼容性分析**跳过**版本判断并记一条 `unknown`，不拿实例名去比。

`diagnostics.startup`、`diagnostics.crash`、`instance.integrity` 自动执行，但结果先经 `AgentDiagnosticProjection`：只留实例名/版本/加载器、Java 主版本、Xmx/Xms、模组数、退出码、崩溃分类、OOM/缺前置等布尔事实、发现的 severity/code/title/hint 与证据 id；Java 路径、数据根、日志/崩溃报告绝对路径、账户、环境变量、原始 stack trace 一律剔除。空结果不报成功。

`instance.context` 和启动诊断按锁定实例解析 Java 与内存，与主页选中项无关。独立自动选择 Java 时，上次缓存或全局指定的路径不代表本次使用的版本。自动分配按当前可用内存和整合包建议重新计算，[手写堆参数](JAVA_MANAGEMENT.md#手写堆参数)对最大堆和初始堆分别生效。修改全局默认值时，实例已有的独立选择仍会生效。

#### 9.4.2 测试启动（Stage 5.1，`AgentLaunchHost`）

`instance.testLaunch` 是异步工具：每次独立调用先审批，批准后由 `AgentTestLaunchRunner` 在隔离工作区启动一次游戏，等里程碑、崩溃或超时。

| 项 | 行为 |
| --- | --- |
| 工作区 | 默认 `<当前游戏目录>/versions/.wtfml/cache/agent-workspaces/<id>/`；用 `VersionManager::copyInstanceFrom()` 复制实例，登记与日志在 `%LOCALAPPDATA%/WTFML/agent/workspaces/`；原实例在启动期间不被写。复制完清掉副本里上一次运行留下的痕迹（实例根的 `*.log`、`logs/`、`crash-reports/`；修复事务播种时同一份规则），这些路径不在事务范围里，不进差异。物理副本在事务结束 7 天后由启动时那趟保守回收删掉，也可在「设置 → 游戏 → 启动器数据 → 管理存储空间… → 缓存和临时文件」中手动清理（`LauncherCacheJanitor`）；登记与 `logsDir` 下的运行日志一律留着 |
| 启动参数 | 复用 `LauncherManager::generateJvmArguments()` 与启动器的资产/库路径；离线、固定测试身份 `WTFML-Test`、不刷新令牌、不连服务器、不下载 Java |
| 里程碑 | `process_started` / `main_menu` / `world_loaded`；标记在 `assets/agent/knowledge/launch_milestones.json`（读不到时判定一律 false，宁可超时）；另看进程退出码、新崩溃报告与 `hs_err_pid` |
| 崩溃判据 | 每轮开始前给工作区版本目录的 `hs_err_pid*.log` 与 `crash-reports/*` 拍基线（文件名 + 大小 + 修改时间）；只有基线之外的**新增或变更**文件才判本次崩溃，基线内未变的记进 `preExistingCrashFiles`。一轮算达标要同时满足：里程碑达成、无新增崩溃、未超时、退出码 0 或由本程序正常停机 |
| 上限 | 超时 1–600 s，观察窗口 0–60 s，重复 1–3 次；每个启动器窗口一次只允许一个测试启动；进程树用 Job Object 清理 |
| 结束与重试 | 每轮等游戏进程退出后再返回结果或开始下一轮。取消后可以立即发起新的测试，原任务的后台准备结果会被丢弃。 |
| 验证目标 | 验证要打到**原来那个失败**上，不是"能进主菜单就算好"。目标按故障类型定（`AgentRepairState::milestoneForFault()`），只取测试启动能观测的两档：Fabric 依赖冲突 / 缺前置 / 加载器版本不足 / Mixin 初始化失败 / Java 版本 / 内存不足 → `main_menu`；世界崩溃、资源包问题、随机崩溃、图形驱动 → `world_loaded`（资源加载完成 / 持续运行 / 渲染就绪观测不到，不拿来当目标）。`repair.verify` 只接受 `process_started` / `main_menu`，世界类故障在修复流程里因此最高只能报"已修复未验证"。达到目标才算"已修复并验证"，否则报告里只能是"已修复未验证" |
| 结论 | `workflow.finish` 的结果带 `verification`（`requiredMilestone` / `reachedMilestone` / `satisfied`）；验证目标没达到时结论写 `fixed_unverified`，不写成 `fixed` |
| 只进副本世界 | `quickPlay.world` 只接受工作区 `saves/` 里已有的世界；源存档不参与启动 |
| 拒绝 | 实例正在运行、缺 Java、`-javaagent`/`-agentlib`/`-Xbootclasspath` 等能加载本地代码的 JVM 参数、工作区路径不匹配 |
| 结果 | `processStarted`、`exitCode`、`startupPhase`、`milestoneReached`、`crashed`、`timedOut`、`newCrashReport`、`crashTriggers`（`new_crash_report` / `new_hs_err_pid` / `crash_log_line` / `abnormal_exit` / `timed_out`）、`testAccountMode`（固定 `offline_dummy`）、`durationMs`、日志引用与证据 id。每个 run 与顶层都带 `failureSummary`（一句原因：缺核心库 / 模组解析冲突 / 原生崩溃 / 首条异常；日志无异常但命中崩溃或超时触发源时回退 `detail` 或 `crashTriggers`）和 `failureSignals[]`（`kind` / `headline` / `exceptionType` / `missingPaths[]` / `excerpt`，最多 4 条）；`evidence[].excerpt` 优先用 `failureSummary`。环境噪音（authlib 401/403、`Failed to fetch user properties`、Realms 认证与 `SignedJWT`、DNS 与连接超时、模组更新/在线数据过期检查、`Can't ping`）及其多行续行单列 `nonFatalSignals[]`，既不进 `failureSummary`，也不否决这一轮；非致命多行 WARN 续行（如 pack metadata 降级读取）继承 WARN 级别。日志由本次捕获的 stdout/stderr 与工作区 `logs/latest.log` 合并，脱敏后写 artifact；`logTail` 取最后 60 行，失败行在更前处时保留最多 4000 字符上下文。`runs[]` 中不再重复携带 `logTail`（保留 `logArtifactId`），仅在失败时在顶层提供一份 `logTail`，成功时省略 `logTail`。**没给 `workspaceId` 的临时工作区跑完即删物理目录**（`workspaceKept: false`）：登记与 `logsDir` 下的运行日志留着，`logArtifactId` / `logRefs` 照旧可读；事务绑定的工作区与显式 `keepWorkspace: true` 的照旧保留。取消（用户中途停止）不删 |
#### 9.4.3 修复事务（Stage 5.2，`AgentRepairHost`）

修复和测试启动按操作时的游戏目录创建并校验工作区。工作区登记所指目录与当前游戏目录不一致时，写入和清理仍会被拒绝。尚未提交、没有文件备份或设置待恢复的旧草稿可直接结束，原实例与旧工作区均保留。

| 工具 | 行为 | 审批 |
| --- | --- | --- |
| `repair.begin` | 复制隔离工作区、记录源实例基线；返回 `transactionId` / `workspaceId` 与预算字段 `scopeBytes` / `budgetBytes` / `grantedBy` / `autoCeilingBytes`；可选 `symptomKey`（从 `diagnostics.crashSnapshot` 的 `signature` 抄来，只允许 `[A-Za-z0-9_.:+\|-]`、≤160 字符；空白先归一成 `_`）；可选 `diskBudgetMb`（1–32768）。预算按**实测范围大小**批：省略时自动批「范围的 1.25 倍、不低于 512 MB」，显式给的值小于实测就抬到实测；批到的预算超过 8 GB 自动上限时这张卡不归计划批准与 Auto-safe 覆盖，要用户点头；范围超过 32 GB 硬上限直接回 `budget_exceeded`，不弹卡。准备工作区失败（预算、磁盘空间、复制、基线）时事务记 `cancelled`、工作区连登记一起删，不占实例。**实例已有活动事务时**回 `transaction_conflict` 并带结构化事实 `data.activeTransaction`（`transactionId` / `workspaceId` / `state` / `updatedAt` / `sameSession` / `workspaceLoadable` / `hasBackup` / `changedFiles` / `draft`）与 `suggestedAction: repair.recover` | `自动审批`/`完全访问` 自动（预算超过自动上限时仍询问）；`逐项确认` 询问 |
| `repair.diff` | 比较工作区与基线，列新增/修改/删除、哈希和配置预览 | 自动 |
| `repair.verify` | 在事务工作区调 `instance.testLaunch`，把里程碑/崩溃/超时写进事务。里程碑只接受 `process_started` / `main_menu`（`world_loaded` 要 `quickPlay.world`，只有 `instance.testLaunch` 能传）；没达标时超时回 `timeout`、其余回 `verification_failed`。顶层直接给 `success` / `milestone` / `exitCode` / `crashDetected` / `crashTriggers` / `testAccountMode` / `preExistingCrashFiles` / `failureSummary` / `failureSignals` / `nonFatalSignals` / `targetSymptomResolved` / `verificationOverridable` / `logArtifactId` / `evidence`，仅在失败时在顶层给一份已脱敏的 `logTail`（成功时省略，嵌套 `verification` 不再重复放 `logTail` 与 `evidence`）：要看全文走 `artifact.read`，不需要去猜工作区路径；失败摘要优先用 `launchFailureFindings` 的一句话原因（含 `Invalid paths argument` 与缺失库文件名），没有才退回 `modResolution`、`run.detail` 或 `summary.problem`。`targetSymptomResolved` 是事务的 `symptomKey` 与本次致命信号比对的结果（一条都不命中即 true）；`verificationOverridable` 为真表示这次没过、但未检测到真实崩溃（`crashDetected=false`）、症状已不在致命信号里、失败原因只剩环境噪音且已到里程碑 —— 结果仍按失败交付（不谎报成功），只给出「可以由用户逐次确认后提交」的标记。日志尾里 Fabric loader 的 `Immediate reason` / `Reason` / `Fix` 三行另抽成 `modResolution`（`firstConflict` / `add` / `remove` / `replace`），没过时 `summary` 直接写第一条冲突，`evidence[].excerpt` 也用它，不再只说「进程在达到观察窗口前退出」。可选 `keepWorkspaceOnFailure`（默认 `false`）：为 `true` 且验证失败时跳过自动回滚，事务落 `failed` 并保留工作区，结果带 `workspaceKept: true` 与 `autoRollback: {skipped: true, reason: "keepWorkspaceOnFailure"}`，随后可用 `repair.finish(rollback)` 收尾。失败文本点名 mixin 配置时，按**工作区** JAR 的声明把配置归属到模组：结果带 `mixinOwners`（配置名 → `{modId, fileName}`）、`mixinConfigsUnresolved` 与 `mixinScan`（读不动的 JAR 数与原因），不按文件名猜 | 事务内自动 |
| `repair.finish` | `commit` 先核对源文件哈希、备份、原子重放差异；`rollback` 只丢弃工作区。验证没过但 `verificationOverridable=true` 时可传 `allowNonFatal: true` 提交：这张卡不归计划批准与 Auto-safe 覆盖，每次都要用户自己点头；事务记录里留下 `allowNonFatalCommit` 与 `committedWithNonFatal`，信号明细原样留在 `verification` 里 | `rollback` 自动；`commit` 按计划覆盖或权限档（`完全访问` 自动并生成「已自动执行」卡，其余询问）；带 `allowNonFatal` 的 `commit` 一律询问 |
| `repair.status` | 列活动/中断事务、状态、验证结果；不返回本机路径 | 自动 |
| `repair.recover` | 处理别的会话留下的活动事务。`action: adopt` 把事务绑到当前会话（写回 `sessionId` / `sessionTitle`，结果带 `adopted: true`），之后按普通活动事务接着做；`action: rollback` 可结束所有**未提交**事务（无原件备份且未进入 `committing`/`committed`，含未备份的 `failed` 事务，判据同 `AgentRepairTransactionRecord::isUncommitted()` 与 `AgentRepairRunner::finish()`），原实例一个字节不碰。已进入提交阶段或存在原件备份时拒绝并给 `suggestedAction: repair.finish` 与同一份 `activeTransaction` 事实（含 `draft` 与 `uncommitted`） | 自动（两档动作都不碰原实例） |

- 范围：`mods`、`config`、`defaultconfigs`、`options`、`settings`；不提交世界/存档。
- 预算：基线范围的总大小按实测批（见上表），不设写死的 512 MB 上限；实例整体 16 GB、范围文件 20000 个、工作区卷剩余空间 ≥ 实例大小 + 1 GB 这三条红线不跟着预算走。
- 准备工作区就失败的事务记 `cancelled` 并删掉工作区；旧版本留下的「没记下基线的 `failed`」不再算活动事务，下一次 `repair.begin` 不必先回滚它。
- 孤儿事务：同实例的活动事务属于别的会话（`sessionId` 不是当前会话）或工作区登记已失效时，下一条用户消息的 `modelContext` 里给一行固定英文提示（事务 id、状态、算不算草稿、出路是 `repair.recover`），不进气泡；模型不必先撞 `repair.begin` 的 `transaction_conflict`。这一行每条消息都算，只查事务记录与工作区登记，不比工作区差异。
- 工作区登记读不出来（登记与 id 不匹配、登记被删、路径不在登记目录下）时，`repair.diff` 与模组工具的错误结果带 `suggestedAction: repair.status`、`suggestedThen: repair.recover` 与 `workspaceRegistrationInvalid: true`；后者让计划步把它归到「原地重试」那一类（见 §8.0）。
- 事务内写工具（`fs.write`、`mods.setEnabled`、`settings.set`）带 `workspaceId` 只改工作区；不带 `workspaceId` 的直接写和 `backup.restore` 在事务活动期间拒绝。
- `settings.set` 在事务内只记旧值/新值，`repair.finish(commit)` 时才通过启动器设置写回；旧值不一致、记录缺 `old` 或 `new`、写入失败都拒绝提交，并把这次已经应用的设置写回旧值。
- `repair.verify` 测试启动先将事务暂存的 `memory.auto`、`memory.xmx`、`memory.xms`、`java.path`、`java.autoSelect` 和 `args.extraJvm` 应用到全局默认值的副本，再按正式启动的规则叠加实例设置、计算内存并处理追加 JVM 参数。测试启动仍遵循隔离工作区的安全限制。
- 提交前逐个核对源文件 SHA-256 等于基线；源文件被外部修改就拒绝并列出文件。
- 提交先把「会被覆盖或删除的原文件」写成一份启动器 Files 备份（`versions/.wtfml/cache/backups/files/<id>`，`trigger=repair.commit`），这次新增的文件和改过的启动设置一起记进清单；备份发布成功之前不碰原实例。没有文件差异也没有设置改动的提交按成功的空操作处理，不写备份，`backupIds` 为空。要备份的原文件超过本次事务的预算（不低于 512 MB）、或备份卷空间不够时整次不提交，原实例一个字节不动。
- 这份备份在实例设置「备份与操作」页的「从快照恢复…」里每次修复一行（「智能体修复前备份：…」）。还原会放回原文件、删掉修复新增的文件（只删内容没变过的，修复后又被改过的保留并在结果里列出）、把设置改回旧值（修复后被玩家改过的那几项列进跳过），还原前先给当前文件做安全备份。`repair.finish` 结果里的 `backupIds` 就是这份备份的 id，`backup.restore` 直接可用。
- 重放中途失败用这份备份回滚：回滚成功就删掉它；回滚失败保留，错误里给出 `backupId` 和还原位置。
- 实例有活动修复事务时，备份页和 `backup.restore` 都拒绝还原（「智能体正在修复此实例，请等修复结束后再还原。」）。
- 启动器启动时后台清掉 30 天前已结束事务的 `transactions/<id>/backups/`；事务记录和 `audit.json` 保留。
- `workflow.finish` 检测到未收尾事务时拒绝报完成；`repair.verify` 可作为计划的验证步，`repair.finish` 可在失败后回滚。
- 病例库（默认关闭，设置页「记住修复病例」）：`repair.verify` 把「症状键、范围/设置/改动类别标签、验证结果」写进 `agent/repair-cases/`，`repair.finish` 只把结果改成 `committed` / `rolled_back`。同签名同动作合并成一条（尝试 +1、成功 +1 看验证），本地按拉普拉斯平滑成功率 + 最近使用排序；相对路径明细只存本地，发给模型的 `priorCases` 只有动作类别与结果。

#### 9.4.4 崩溃快照与日志检索（Stage 5.3）

规则不写在提示词和 C++ 里：崩溃签名在 `assets/agent/knowledge/crash_rules.json`，启动里程碑标记在 `launch_milestones.json`，字段与置信度算法见该目录的 `README.md`。`AgentKnowledgeRules` 负责加载与校验（坏规则跳过并记 `problems`）；读不到规则时快照只给事实，`matchedRules` 为空。

| 工具 | 读什么 | 关键行为 |
| --- | --- | --- |
| `diagnostics.crashSnapshot` | 最新崩溃报告；没有报告就用日志尾（512 KB） | `phase`、`suggestedAction` 取最高优先级命中规则；`suspects` 按证据分档；`knowledgeVersion` + `knowledgeProblems` 标明用的是哪版规则 |
| `logs.search` | 实例 `logs/latest.log` → 实例 `logs/debug.log` → 数据根 `latest.log` → 启动器目录 `logs/wtfml.log`（`source=auto`/`instance`/`instance-debug`/`shared`/`launcher`） | 只做字面量匹配；同一份日志的行索引按文件大小 + 修改时间缓存 |
| `logs.readRange` | 同上 | 用行偏移表直接定位，不把整份日志读进内存 |
| `crash.readFull` | `crash.list` 列出的某一份报告 | 原文换掉本机路径后进模型可读 artifact，再用 `artifact.read` 按偏移取；分段摘要用来定位读哪一段 |

嫌疑模组的角色与置信度由证据类型决定，不由模型或规则自说：

| 证据 | `role` | `confidence` |
| --- | --- | --- |
| `Mixin apply for mod X failed`，或 mod id 出现在失败区栈帧里 | `candidate` | 规则基础值 + 0.12 |
| 崩溃文本点名的 mixin 配置能由 JAR 声明归属到某个模组 | `candidate` | 规则基础值 + 0.05 |
| 只在报告头 `Suspected Mods`、模组清单或规则 `suspects` 里出现 | `related` | ≤0.4 |
| mixin 配置读不到归属 | `related`（`modId=unknown`） | ≤0.4 |

`confidenceBasis` 是给模型的结构化字符串，整条不走翻译：`<命中规则或 no-rule> + <分档：stack frame / mixin config / mention only>`，有具体细节时用 `: ` 接在后面（例如 `MIXIN_APPLY_FAILED + mixin config: mixin 配置 examplemod.mixins.json`）。

上限：置信度封顶 0.95，不返回 1.0；`matchedRules` ≤8、嫌疑 ≤8、`causeChain` ≤8、建议验证 ≤8；证据 `id`/`kind`/`source`/`capturedAt`/`sha256`/`excerpt`，摘录 ≤1200 字符且已脱敏。mixin 配置归属只读 JAR 里的声明（`fabric.mod.json`、`quilt.mod.json`、`META-INF/mods.toml`、`META-INF/neoforge.mods.toml`、`META-INF/MANIFEST.MF`），读不到就标 `unknown`，不按文件名猜。嵌套 JAR（`META-INF/jars/` 下的 `.jar`、声明的 `jars[].file`、`jarjar/metadata.json`）里的子模组同样读，归属记外层文件名；配置名认 `examplemod.mixins.json`、`mixins.create.json`、`sodium-mixins.json` / `sodium_mixins.json` 三种写法；`mods.toml` 的 `modId` 只取 `[[mods]]` 段里的。

限制：日志搜索在调用线程上顺序扫描，100 MB 实测见 [PERFORMANCE](../dev/PERFORMANCE.md)；超过 6 s 预算回部分结果并标 `truncated`。正则搜索未开放。

日志与崩溃报告进模型、进 artifact 前统一过 `AgentDiagnosticProjection::scrubLogText()`：先遮凭据（`AgentRedaction`），再把本机绝对路径换成 `<path>`，然后把启动参数里的 `--accessToken` / `--uuid` / `--username` / `--xuid` / `--clientid` / `--userProperties` 的值、MAC 地址、Windows 用户 SID、`HWID` / `MachineGuid` / `serial` 这类硬件标识字段换成占位符，最后把本机账户名（`USERNAME` / `USER` / 主目录最后一段；短于 4 个字符的不动）整词换成 `<user>`。显卡/驱动/音频设备型号不在剔除范围：它们是判断驱动问题的证据。

#### 9.4.5 模组兼容与文件修复（Stage 5.4）

本地声明解析在 `src/operations/ModDeclarations`（升级评估与智能体共用一份，不读界面、不读盘），判定在 `src/agent/AgentModCompat`，平台查询、下载与核心文件修复经 `AgentModHost`（`src/controllers/AgentModPlatform` + `DownloadManager` + `VersionManager`）。

| 工具 | 平台/网络 | 写盘 | 审批 |
| --- | --- | --- | --- |
| `mods.analyzeCompatibility` | 默认询问平台；`offline=true` 只做本地；传 `workspaceId` 可静态复检事务工作区；`filesArtifactId` 附带 Fabric/Quilt 声明的 `environment`；可选/软依赖、错误加载器内部 id 与未查询的平台不算缺前置/问题 | 不写 | 本地自动；平台查询在 `自动审批`/`完全访问` 自动，`逐项确认` 首次按实例确认，严格外发每次 |
| `mods.verifyFiles` | 只有 `platform=true` 才查 | 不写 | 本地自动；平台查询同上 |
| `mods.installFix` | 按 `source` 解析下载地址 + 下载（Modrinth / CurseForge） | 只写事务工作区 | 同事务工作区在 `自动审批`/`完全访问` 或已批准计划内自动，`逐项确认` 每次 |
| `mods.listIssues` | 不查平台，只列目录核对清单指纹（不解析 jar） | 不写 | 自动 |
| `instance.repairCore` | 官方源重下；返回 `changedFiles` 与 `profile` 检查 | 写共享 `libraries/`、`assets/`、客户端 jar | 每次 |

平台查询的边界：兼容分析按哈希只把 SHA-1 发给 Modrinth（**不发文件名**），每批 ≤100、每次 ≤2000 个哈希、总时限 180 s；`mods.listVersions` / `mods.installFix` 按 `source`（`modrinth` / `curseforge`）向对应平台查项目版本与下载地址，CurseForge 的接口根和 key 走 `ModpackImport::curseForgeApiBase()` 与 `LauncherSettings`，不把 key 发往其它域名。元数据请求遇瞬时断连、408 或 5xx 在 15 秒整项预算内自动重试最多 3 次，429 与其余 4xx 不重试；指定 `versionId` 的 CurseForge `installFix` 先走单文件接口 `/mods/{id}/files/{fileId}`，404 或解析不合格才退回完整版本列表。失败时日志记脱敏 URL（去用户信息与片段）、HTTP 状态与 Qt 错误码；未填 key 时连接失败（含状态 0）的提示带 `ModpackImport::curseForgeKeyHint()`。严格外发下每次确认；非严格外发时，「自动审批」与「完全访问」自动放行，「逐项确认」同一实例在同一会话里确认一次。必要前置在所选平台找不到时整批停止，不按名称搜索替代品。

问题类型：

| 类型 | 判据 |
| --- | --- |
| `missing_dependency` | 声明要求的 required 前置没有启用的文件；只有 `.jar.disabled` 时在 `detail` 里点名 |
| `incompatible_version` | 声明的游戏/加载器/Java 范围不满足，或平台记录的这一版不支持当前实例 |
| `loader_mismatch` | 声明（或平台记录）的加载器与实例不一致；Quilt 实例允许 Fabric 模组 |
| `duplicate_mod` | 两个及以上**顶层**文件声明同一个 mod id（都启用是 problem，含停用文件是 warning）；顶层模组与别的模组嵌套库同名不报 duplicate_mod |
| `corrupt_file` | 读不到条目表、zip 坏、文件大小为 0、复制后哈希不符 |
| `unknown` | 没有可识别声明、读不到 mod id、范围无法解析、平台没认出哈希（平台查询没问成时**不**逐文件报这个） |

`mods.installFix` 的写入顺序：解析目标 → 按工作区全量启用 `.jar` SHA-1 去重（异名同哈希保留原文件名不重下，自动前置记入 `skippedDependencies` `reason: "same_sha1"`，主目标保留原文件并计入 `skippedExisting`）→ 下载到 `agent/staging/<事务>-<uuid>/` → 校验大小与 SHA-1 → 保留本事务已改过或已启用且满足主目标要求且不低于平台目标版本的同 mod id 自动前置（`skippedDependencies` `reason: "changed_by_transaction"` / `"already_installed"`）→ 复制到工作区 `versions/<id>/mods/` 的临时名 → 再校验一次哈希 → 改名落盘。写入失败时先清理本次写入，再恢复已移到替换暂存目录的旧文件。单文件 ≤100 MB、单事务 ≤500 MB、≤10 个文件。目标文件名、下载地址与哈希全部来自平台记录，不接受任意 URL。

平台元数据查询扩展：`resources.search` 与 `mods.projectInfo` 透出 Modrinth 的 `clientSide`/`serverSide`；`mods.projectInfo` 传 `includeBody: true` 时返回脱敏并截断（≤1500 字）的项目正文；`mods.listVersions` 传 `includeDependencies: true` 时额外返回 `fileName` 与 `requiredDependencies`（默认仍只回精简 6 字段）；`mods.resolveProject` 仅命中禁用文件时在 `data.disabledFiles` 列出禁用文件名，传 `includeDisabled: true` 可认领禁用文件。嵌套 JAR（`jars` / `jarjar/metadata.json`）缓存 schema 升至 v4，同时提取 `game`/`depends`/`breaks` 纳入兼容分析与依赖图（`mods.dependencyGraph` 同样支持可选 `workspaceId`）。

问题列表的顺序与去重：先按严重度稳定排序（problem → warning → info），去重键是 `(type, severity, modId, detail)`。合并后保留第一条的字段，同一个键出现在多个文件里时追加 `fileNames`（去重，最多 5 个）与 `occurrences`（合并条数），`evidenceBasis` 取并集并保持先后顺序。整份去重后的列表与依赖图一起按清单指纹缓存，`mods.analyzeCompatibility` 只交付前 20 条，剩下的由 `mods.listIssues` 按 `graphRef` 分页取；两次调用读的是同一份缓存。分析开始时另存一份顶层清单指纹，`mods.listIssues` 每次只列一次目录按同一口径现算比对，模组增删或启停变了就报过期，不解析 jar。

限制：平台只覆盖 Modrinth 上认得出的文件；`repairCore` 不保留旧副本，失败按官方哈希重下恢复。

#### 9.4.6 依赖感知二分（Stage 5.5）

`mods.bisect` 在工具内部完成多轮启动，不让模型逐步调 `mods.setEnabled` / `instance.testLaunch`（也绕开单轮 8 次工具调用）。纯状态机在 `src/agent/AgentModBisect`，启动、重置工作区与清理在现场层（`AgentModToolEngine`）。

| 项 | 行为 |
| --- | --- |
| 前置 | 必须有活动事务与登记工作区；没有就拒绝。每次计划单独审批 |
| 候选 | 工作区 `mods/` 里启用的模组；加载器/API 前置（`fabric-api`、`forge`、`neoforge`、`quilt_loader` 等）始终启用，任何被保留模组的 required 前置跟着启用（`respectDependencies=false` 可关） |
| 优先 | `prioritizedCandidates`（一般来自 `diagnostics.crashSnapshot` 的嫌疑）排最前，先单独试一轮；其余按最近修改时间、文件名排序 |
| 每轮 | 按集合改 `.jar` ↔ `.jar.disabled`、把 `config/` 与 `options.txt` 恢复到二分开始时的快照、清掉 `logs/`、`crash-reports/`、`hs_err_pid*`，再启动一次（里程碑 `main_menu`，超时 10–600 s） |
| 判定 | 进程崩溃或出现新崩溃报告算"复现"；到主菜单算"不复现"；进程没起来算基础设施失败，连续 3 次就停 |
| 结果 | `single` / `pair` / `set` / `not_found`（停用全部候选仍崩）/ `not_reproducible`（基线不崩）/ `inconclusive`（确认不一致或连续启动失败）；`culprits` 只列责任模组，`minimalSet` 含被依赖带进来的前置 |
| 收尾 | 恢复模组启停与 `config/`、`options.txt`，删掉快照目录；只留每轮证据（目的、启用数、是否崩溃）与结果 |

上限：默认 8 次、最多 20 次启动；默认 45 分钟；每次启动 10–600 s；`repeatPerCandidate` 1–3。启动次数或时间用完就停在当前最小集合并标 `budgetExhausted`。二分不下载、不改世界、不写原实例。

限制：二分只判断"哪些模组一起启用会崩"，不做修复；确认阶段出现不一致时最多加跑一轮，仍不一致回 `inconclusive`，不猜责任模组。

#### 9.4.7 事务工作区自动授权（Stage 5.7，D12）

权限档在「自动审批」或「完全访问」时自动启用的事务授权机制：隔离副本里的修改与测试启动自动放行，并在验证失败时自动回滚与落盘审计。实现分两层——`AgentAutoSafe::Authorizer` 记事务绑定、启动次数与审计，`AgentCompositeToolEngine` 在策略放行时自动推进执行（并在「完全访问」自动执行落盘写时收集 `AutoExecutedRecord`）。

| 项 | 行为 |
| --- | --- |
| 启用条件 | 权限档为 `auto`（自动审批）或 `full`（完全访问）时常开；切到 `ask`（逐项确认）时关闭 |
| 范围 | 放行四类：同一事务工作区里的 `fs.write`、`mods.setEnabled`、`mods.remove`、`mods.installFix`、带 `workspaceId` 的 `settings.set`（底线清单里的键除外）；工作区内的 `instance.testLaunch` 与 `mods.bisect`（计启动次数）；`repair.begin`；`backup.create`。不带 `workspaceId` 的 `instance.testLaunch` 在「自动审批」与「完全访问」档同样放行并计启动次数：它自己新建一份临时工作区，不碰原实例。其余写操作按权限档判定（见 §9.2） |
| 时效 | 不设时长与启动次数上限，启动次数只进审计 |
| 硬禁止 | `fs.write` 路径带 `..`（越出工作区）。底线 6 项由 `AgentApprovalPolicy::alwaysConfirm()` 在前段直接判成逐次确认 |
| 自动回滚 | `repair.verify` 失败时事务工具自动调 `repair.finish(rollback)`，把回滚结果并进验证结果（`autoRollback.ok`）。工作流认这一条：事务已回滚就回到 `Collect`，不再停在 `Failed` 建议再调 `repair.finish`。回滚在飞时取消不会再对同一 `toolCallId` 补一条取消结果，回滚收尾时交付唯一一条合并结果。显式传 `keepWorkspaceOnFailure: true` 时跳过自动回滚，事务落 `failed` 并保留工作区，之后仍可用 `repair.finish(rollback)` 收敛；默认行为不变 |
| 绑定与失效 | `AgentCompositeToolEngine` 在**每次**工具调用前调 `Authorizer::revalidate()` 复核会话与实例，切会话/换实例/关窗清状态；关窗时停测试进程。事务结束只清事务绑定，下一个 `repair.begin` 换绑新事务 |
| 审计 | 事务结束写 `agent/transactions/<id>/audit.json`：实例、事务、实际操作（覆盖计划内与自动放行的 `repair.begin` / 事务内写入 / `repair.verify` / 启动工具终态，不提前记 `pending`）、启动次数（含 `repair.verify` / `instance.testLaunch` / `mods.bisect`）、验证（剥离 `logTail` 与 `evidence`）、最终状态、回滚结果；同时挂进 `repair.finish` 的结果数据 |

事务与工作区取自本处置的任务状态（`AgentRepairState` 里的 `transactionId`），每次工具调用前向事务记录现查刷新；调用省略 `workspaceId` / `transactionId` 时由执行控制器按活动事务自动注入，显式值不覆盖。

限制：事务工作区自动授权不跳过外发确认（D11）与底线 6 项；`mods.bisect` 的一次授权按它的启动上限记启动次数，不做更细的逐轮记账。

#### 9.4.8 加载器

| 工具 | 风险/审批 | 说明 |
| --- | --- | --- |
| `loader.listVersions` | 只读（元数据） | 指定 Minecraft 版本可装的加载器版本（新到旧）+ 稳定档标记；走 `VersionManager::requestLoaderVersions` 的同一份列表与镜像规则（NeoForge 无条件同时问镜像，Forge 在选了镜像源时同时问镜像）。宿主异步等回复（35 秒看门狗，不开嵌套事件循环），同 `(gameVersion, loaderKind)` 的成功列表短缓存 60 秒并复用在飞请求；超时回 `timeout`、网络失败回 `network_error`，均可重试 |
| `loader.inspect` | 只读（元数据） | 先回实例识别字段（`instanceId` / `minecraftVersion` / `minecraftVersionSource` / `loader`），再对比当前版本与可装列表：`available` / `candidateCount` / `currentLoaderVersion` / `isNewer`（`isNewerKnown` 为假表示两个版本不在同一张表里、比不了）/ `canInstall` / `requiredCapability`。加载器类型按显式参数 → 实例事实 → 展示字段 → `wtfml.meta` 依次识别，扁平 Forge 实例按版本 json 的 `libraries` 认成 Forge，目标版本来自 Forge 列表而不是 Fabric。`canInstall` 按真实条件算：会话只读或宿主没接上时为 false 并给 `requiredCapability=loader.install`；目标版本不在可用列表里时也为 false 并写明原因；可写且版本在列表里时为 true，`note` 给出 `loader.install` → `loader.attach` → `loader.verify` 的下一步（扁平 Forge 建议用 `loader.install` 补自包含 profile）。可传 `minecraftVersion` 显式指定要查的版本；版本认不出或来源冲突时回 `available=false` 与原因 |
| `loader.install` | 写（`逐项确认`/`自动审批` 计划外确认，计划内由已批准计划覆盖；`完全访问` 自动并生成带「撤销安装」按钮的「已自动执行」卡） | 把指定版本装成**独立的**版本目录（`versions/<loaderId>/`），**不碰任何实例**；钉死的版本号不查可用列表（那份列表要联网，拉不到不再整条失败；版本号先按路径段规矩过一遍），装完核对目录。安装器 Java 由宿主按启动器设置/本机已发现的运行时自动解析后传给安装器，不要求 `javaPath` 参数；失败原因脱敏且不返回本机 Java 路径。两种合法形态都算装好：继承型薄壳 json（带 `inheritsFrom`）与**扁平自包含目录**（没有 `inheritsFrom`，自带客户端 jar、完整 `libraries`、`mainClass` 与 `clientVersion` —— 本程序安装器装出来的就是这一种）。扁平目录额外核对客户端 jar、加载器坐标与 `clientVersion`；结果里同时报 `installedLoaderId` 与同值的 `loaderId`（计划引用哪个字段都能解析）、`layout`（`flat` / `inherited`），`nextStep` 写清 `loader.attach` 与「对同一版本执行 attach 不会产生改动；如需重建档案，请安装其他版本后再 attach」。其它核对失败时，只有安装前目标不存在、安装回报的 id 与目标一致、游戏根目录未变，才尝试清理本次创建的派生版本目录。清理要求目录及元数据无链接、json 的 id 与目录名一致，且目录里没有 `mods/` `saves/` `config/` `logs/` `crash-reports/` 任一个（那是玩家已经在用的实例目录）。共享库和资源继续保留，清理成功在结果中给出 `removedVersionDir`。宿主已有安装或下载在进行、或已有一次加载器安装在飞时当场拒绝，不等终态信号；终态信号按这一发要装的目录名认（算不出来时退到「版本管理器已不在装加载器」），无关的并发下载不会误收尾。 |
| `loader.attach` | 写（`逐项确认`/`自动审批` 计划外确认，计划内由已批准计划覆盖；`完全访问` 自动并生成带「还原」按钮的「已自动执行」卡） | 先存可校验快照（版本 json、`wtfml.meta`、必要时客户端 jar），再原子落盘。实例与目标加载器目录的版本 json 都走 `InstanceFiles::jsonPath()` 解析，不按 `<id>.json` 硬拼。扁平实例（目标或实例自己有一边没有 `inheritsFrom`）走**整份换核心**：以目标加载器目录的 json 为新底座，`id` 改成实例名、去掉 `inheritsFrom`，旧 `libraries` / `mainClass` / `arguments.jvm` / `arguments.game` 一律不保留（只往扁平 json 里写 `inheritsFrom` 会被合并规则的「子赢」反盖回旧加载器坐标），源实例里非核心的自定义字段与 `arguments.default-user-jvm` 原样保留；随后同步 `wtfml.meta` 的 `loaderName` / `loaderVersion` / `realVersion`（`instanceId` 等其它字段保留），客户端 jar 与目标不一致时先存 pre-image 再原子替换，最后让宿主丢掉该版本的 json / meta 缓存。两边都是继承型薄壳 json 时只改 `inheritsFrom`。目标目录的 `clientVersion` 与实例当前的 Minecraft 版本不一致时拒绝（只切加载器，不换游戏版本）。写后回读核对；只有实例侧 `jsonExists` 为真、目标档案解析可用且已是目标加载器类型 + 版本时才幂等回 `changed=false`，档案缺失则照常写回（`changed=true`）。结果带解析后的 `jsonPath`，改名遗留、不被解析到的另一份版本 json 保留并列进 `preservedJsonPaths` |
| `loader.verify` | 只读 | 实例挂在哪（`layout`：`inherited` / `flat` / `vanilla`）、加载器目录在不在或扁平目录自带加载器（`loaderAvailable`）、与期望版本是否一致（`matches`）。宿主按 `InstanceFiles::jsonPath()` 读版本 json 并回 `relativeJsonPath`；实例版本 json 缺失时 `layout=vanilla`、`loaderAvailable=false`。扁平实例按版本 json 的 `libraries` 认加载器类型与版本，不因 `wtfml.meta` 缺那两格就报“没有可用的加载器目录”。`matches` 只在 `loaderAvailable` 为真时才可能为真；摘要区分「档案在但版本不符」「档案缺失」「原版」 |
| `loader.rollback` | 写（`逐项确认`/`自动审批` 计划外确认，计划内由已批准计划覆盖；`完全访问` 自动并生成带「还原」按钮的「已自动执行」卡） | 写前同样对当前那几份文件存一份快照，再把记录里的每一份（版本 json、`wtfml.meta`、客户端 jar）还原成切换之前；幂等，支持从「已自动执行」卡撤销回滚 |

设计要点：

- **不覆盖旧加载器目录**：新版本装成新目录，切换是单独一步。旧目录与 `libraries/` 都可能被别的实例共享。
- **安装留一份记录**：`AgentLoaderInstall::prepare()` 在下载之前把 `agent/transactions/installs/install-<id>/manifest.json` 落稳（加载器种类、版本、Minecraft 版本、目标 id、staging、状态），回读核对之后才允许下载。装完用 `verifyInstalled()` 核对（两种形态见上表，库文件只核 json 里写明路径的那些、按 `rules` 过滤当前平台）；失败把状态记成 `failed` 并保留 staging 记录，下一次定向恢复从它开始，不重新下一遍。完全访问下的「撤销安装」调用 `AgentLoaderInstall::discardHalfInstalled()` 清理本次新建目录。
- **先快照再写**：`AgentLoaderTransaction::prepare()` 把改动前那几份文件的原字节写进 `agent/transactions/loader-<id>/snapshots/`，**回读核对 sha256 之后**才允许动真实文件；清单记 `{instanceId, relativeJsonPath, oldSha256, oldLoaderId, newLoaderId, state, extraFiles}`（schema 2；`extraFiles` 是 `wtfml.meta` 与客户端 jar，旧 schema 1 的记录照旧只还原 json）。`loader.rollback` 同样先对当前那几份留快照，保证可逆。
- **原子写 + 回读**：`QSaveFile` 写实例 json 与客户端 jar，写完再读一次确认认出的加载器就是目标；中间任何一步失败都拿快照整份还原，不让实例停在半切状态。回滚结果里的 `restored` 用记录中解析过的 json 相对路径。
- **改名实例**：实例目录被外部改名后，版本 json 还叫旧名字；`loader.verify` / `loader.attach` / `loader.rollback` 统一按 `InstanceFiles::jsonPath()` 读写那一份。替换不会另起 `<实例名>.json`；目录里确实还留着另一份版本 json 时，`loader.attach` 在 `preservedJsonPaths` 里列出它，不静默删。
- **回滚不承担垃圾回收**：只恢复记录里那几份文件、把档案标 `rolled_back`；新装目录与共享库保留，报 `cleanupRequired: false`。重复回滚是"已经一致"，不报错。
- **独立于工作区事务**：三个写工具不要求 `workspaceId`，按权限档判定；逐项确认与自动审批档下逐次确认，完全访问档下自动执行并附带可撤销的「已自动执行」卡。

限制：没有 `loader.cleanup`（无人引用的加载器目录清理还没做，回滚只报"目录留着"）；`loader.install` 等 `versionDownloadFinished`，最长 15 分钟；版本列表缓存只存成功结果，失败要重新查。

#### 9.4.9 启动与安装游戏工具（`play.*`，`AgentPlayHost`）

7 个 `play.*` 工具在统一会话中直接可用，不锁会话实例。引擎是 `src/agent/AgentPlayToolEngine.cpp`，只认宿主接口 `src/agent/AgentPlayHost.hpp`，实现 `src/controllers/AgentPlayHostImpl.cpp`。参数一律 `additionalProperties=false`；异步工具先回 `Pending`，终态经 `AgentToolSink` 交回，不开嵌套事件循环。

| 工具 | 参数 | 审批 | 返回 |
| --- | --- | --- | --- |
| `play.instances` | `{query?, limit ≤200 = 20, detail: summary\|full = summary}` | 只读，三档自动 | 默认 `summary`：只回锁定实例、最近 5 个与收藏（`lockedInstanceId` 点名锁定的那个），其余只给 `total`；带 `query`（名称/目录名/版本/加载器子串）时按命中给；`detail=full` 才是整份清单（≤200 条 `{id, name, minecraftVersion, loader{type, version}, favorite, recentRank}`），超了标 `truncated`；不含路径 |
| `play.launch` | `{instanceId}` | 写工具，三档自动 | `Pending`；启动任务结束回 `{started, instanceId, failReason?}` |
| `play.gameVersions` | `{query?, type: release\|snapshot\|all = release, limit ≤50 = 20}` | 只读，三档自动 | `{versions[{id, type}], truncated}` |
| `play.loaderVersions` | `{minecraftVersion, loader: fabric\|forge\|neoforge\|quilt}` | 只读，三档自动 | `{versions[], stable[], truncated}`，新到旧，≤40 |
| `play.searchModpacks` | `{query, minecraftVersion?, loader?, source?: modrinth\|curseforge, limit ≤10 = 5}` | 平台查询（`自动审批`/`完全访问` 自动，`逐项确认` 或严格外发下询问） | `{hits[{source, projectId, title, summary, downloads, gameVersions[], loaders[], alsoOn?}], partial?}`；不含地址 |
| `play.modpackVersions` | `{source, projectId, minecraftVersion?}` | 平台查询（同上） | ≤20 条 `{versionId, name, versionNumber, gameVersions[], loaders[], fileSize, published}`；完整的 `VersionEntry` 按 `(source, projectId, versionId)` 留在宿主的会话缓存里，下载地址不进模型 |
| `play.install` | `{kind: vanilla\|loader\|modpack, instanceName, minecraftVersion?, loader?{type, version}, modpack?{source, projectId, versionId}}` | 写工具（`逐项确认`/`自动审批` 计划外确认一次，计划内由已批准计划覆盖；`完全访问` 自动执行并生成带「删除此实例」按钮的「已自动执行」卡） | 放行后回 `{queued, taskId, instanceName, waiting}`；拒绝回 `denied` |

`play.searchModpacks` 不带 `source` 时两个源都搜（Modrinth 与 CurseForge），都回来之后按下载量降序合并：标题转小写、去掉非字母数字之后相同的几条只留下载量大的一条，另一家的来源写进 `alsoOn`，最后截到 `limit`。一个源失败时用另一个源的结果，`data.partial` 列出失败的源；两个都失败才按工具错误上报。同一组参数（`source`、`query`、`minecraftVersion`、`loader`）在一次运行里只发一次请求，再来一次直接回上次那份，摘要写「与上次相同的搜索，结果未变。」。

`play.launch` 的 `instanceId` 取自 `play.instances`，宿主每次对照当前游戏目录的已安装实例现查，不存在或正在安装、导入的回 `InstanceUnavailable`。启动前先做登录判断：没有可用账号时先登微软账号，登录成功后接着启动。

`play.install` 的校验与执行：

- **审批前**（宿主同步校验，不合格直接回错误，不弹卡）：名称过 `InstanceFiles::validateDirName()` 与 `DownloadQueueController::reservationProblem()`；与已有实例或未完成安装重名时回错误并给 `suggestedName`，由模型再问用户，不弹「校验并修复」；有未完成的整合包导入记录直接报错；`vanilla` / `loader` 的 `minecraftVersion` 必须在在线清单里，`loader.version` 必须在 `play.loaderVersions` 的结果里，或者是 `latest` / `stable`；`modpack` 的 `(source, projectId, versionId)` 必须在本会话缓存里。
- **审批卡**：数据整块放在审批请求的 `play` 对象里，`rows` 不再发，`preview`（审批请求的通封套键）留空串：`instanceName`、`minecraftVersion`、`loader{type, version}`（`type` 用显示名 NeoForge / Forge / Fabric / Quilt，不知道版本时 `version` 为空）、`modpack`（只有项目标题）、`modpackVersion`（版本名去掉与标题在单词边界上的公共前缀、再掐掉首尾的 `-_ `）、`source`（显示名）、`downloadSize`（压缩包字节数）；没有的键不写。行、标签与配色在 `ui/AgentApprovalCard.cpp`；按钮「安装并启动」「取消」（`approveText` / `denyText`），安装确认卡不设默认按钮，回车不误触安装。
- **卡上那两行提醒都不拦安装**：`account` 在账号没就绪时写「未登录，安装完成后需登录才能启动」，登录过期时写「登录已过期，安装完成后需重新登录才能启动」，就绪时不带这个键；`java` 只对整合包和带加载器的版本算，现读一次该游戏版本的 `javaVersion.majorVersion`（`VersionManager::inspectVersionDetails()`），本机没有够新的 Java 时写「将自动下载 Java 21」这种话，15 秒读不到或读失败时不带这个键，装的时候照样会自动处理。
- **批准后**：`vanilla` / `loader` 走 `InstallPageController::enqueueInstall()`，`modpack` 走 `ResourceInstallController::installModpackConfirmed()` 并带上搜到的那条 hit 的图标身份（`ResourceCatalog::Hit::iconCacheId()`），实例图标用项目 logo；随后把 `(taskId, instanceName)` 交给 `PlayAfterInstall`，任务成功就正式启动，失败与取消都不启动。装 Fabric 时与安装页默认一致，带上 Fabric API。模型不在这条链上等结果，但结果会**回到这条对话**（见下一节）。
- **装完的结果回到对话**：`PlayAfterInstall` 在终态时往批准那张卡所属的会话追加一条本地助手消息——「X 已启动。」「X 已装好，但没有启动：原因」「X 安装失败：原因」「X 的安装已取消。」「X 已装好，登录后自动启动。」。消息落盘，下一轮随历史发给模型；失败原因原样带出（Java 自动下载失败中止整条安装时，那一条原因也在里面）。用户中途换了会话时只写盘，不动屏上那一段。这一条链上的导入既弹出「整合包已安装」完成提示，也不弹「导入失败」：原因只在 HUD 浮层和对话里说一遍，任务中心的记录照旧；手工导入的两种提示都不变。
- **没登录不启动**：装好那一刻账号没就绪（没有离线账号、没登录，或需要重新登录）就不启动，只记下这一个实例：HUD 浮层的登录行写「尚未登录账号」和一个「登录」按钮，登录成功或选中离线账号之后自动启动，只触发一次；待启动记录只在内存里。
- **安装后的内存提醒**按新安装实例本次生效的堆上限判断。手动上限低于包声明的要求时，在对话里提示一次并保留原设置。判断顺序见[整合包内存](MODPACK_IMPORT.md#整合包内存)。
- **取消**：会话停止或取消时，引擎把在飞的调用逐个回 `Cancelled`。

限制：安装完成后自动启动只在本次运行内有效，重启后续装完成不自动启动；等登录的那一个实例也只记在内存里。搜索结果与图标身份的缓存只放内存，重启启动器后同一组参数会重新请求。

#### 9.4.10 操作报告只读工具（`operations.*`）

升级失败、导入、迁移这类文件操作失败时，启动器把原因写进 `<游戏目录>/versions/.wtfml/cache/operation-reports/<id>.json` 与 `<id>.json.failure.txt`；任务详情交给智能体的是报告 id 与已脱敏的明细开头，不是绝对路径（`fs.read` 只收实例内相对路径，给路径只会让模型去撞那一面墙）。引擎是 `src/agent/AgentOperationReportTools.cpp`，不经宿主，直接读启动器数据目录；**不需要实例锁**（会话级作用域，服务端会话也下发）。

| 工具 | 参数 | 审批 | 返回 |
| --- | --- | --- | --- |
| `operations.list` | `{kind?, instanceId?, limit?}`（`limit` 1–20，默认 5） | 只读；外发按「其他文本」判（逐项确认档逐次，自动审批 / 完全访问档自动，严格外发逐次） | 按文件时间新到旧列报告：`{reportId, kind, title, instanceId, startedAt, complete, failedFiles, failureReason（200 字）}`；一次最多扫 200 份 |
| `operations.report` | `{reportId}` | 同上 | `kind`、`instanceId`、`failureReason`、`summary`（`Report::summaryText()`）、`unfinished`（未完成项前 50 条：`path` / `state` / `reason`；条目带结构化补充时多一格 `detail`，模组适配那类是项目键、标题、选中发行版、前置及其支持的加载器）与 `unfinishedTotal`、`<报告>.failure.txt` 全文（读盘 ≤256 KB，内联 ≤16 KB，超出落模型可读 artifact） |

- **路径只由 `OperationReport::reportPath()` 拼**：`reportId` 必须过 `OperationReport::validId()`（UUID 形状），不接受任何路径参数；非 UUID 回 `invalid_arguments`，合法但盘上没有回 `not_found`。
- **正文先过 `AgentRedaction`（凭据）再过 `AgentDiagnosticProjection::scrubLogText()`**（本机路径、账户与硬件痕迹）：原因报告里的 `报告：` / `目标：` / `暂存：` 几行绝对路径进模型前换成 `<path>`。
- **升级失败的交接文本**（`src/controllers/InstanceUpdateFlow.cpp`）：`state->problem` 里写 `reportId=<uuid>` 与脱敏后的 `failureText()` 前 2 KB，盘上那份路径只进启动器日志；「询问智能体」的提示补一句「失败明细用 `operations.report` 按正文里的 reportId 读，读不到先调 `operations.list`」，正文超预算时照旧走 `handoffContext()` 落 artifact。`assets/agent/skills/upgrade.md` 写明同一条规矩。

#### 9.4.11 游戏内提问工具（`game.*`，#204）

玩家在游戏里用 `/wtf` 提问，模组把问题与现场发给启动器（`src/agent/GameBridge.cpp`：只监听 `127.0.0.1` 的随机端口，每次启动发一条 32 字节十六进制令牌，会话结束令牌作废并断开；一行一条 UTF-8 JSON，单行上限 1 MiB）。四个工具都是只读、三档权限下自动放行、不弹确认，只在设置「游戏内提问」开着时下发（默认关），会话中途不增减。引擎是 `src/agent/AgentGameToolEngine.cpp`，只认宿主接口 `src/agent/AgentGameHost.hpp`，实现 `src/controllers/AgentGameHostImpl.cpp`（包着 `GameBridge`，问当前连着的那个会话）。异步，先回 `Pending`，终态经 `AgentToolSink` 交回，最长等 5 秒。

| 工具 | 参数 | 审批 | 返回 |
| --- | --- | --- | --- |
| `game.context` | 无 | 只读，三档自动 | 正在跑的游戏里的现场：版本、加载器、维度、手持物品、是否多人 |
| `game.items` | `{text, limit ≤50 = 20}` | 只读，三档自动 | `{items[{id, name}], total, truncated}`；按名字找物品 ID |
| `game.recipes` | `{item, mode: make\|use = make, limit ≤20 = 10}` | 只读，三档自动 | `{recipes[{id, type, station, result, results, source, ingredients, raw}], complete, total, truncated}`；`ingredients` 是合并后的材料表，见下；`complete` 为假表示服务器未提供全部配方 |
| `game.perf` | `{seconds 1–60 = 10}` | 只读，三档自动 | 模组一帧一帧记下来的帧时间：`{supported, sampling: frame, windowSeconds, frames, observedSeconds, frameMs{avg, p95, max}, fps{avg}, stutter{over50ms}, series[{second, frames, frameMsAvg, frameMsMax}], fpsCounter, renderer{vendor, renderer, version}, settings{renderDistance, simulationDistance, maxFps, vsync, graphics, particles}, world{dimension, entities, chunks, blockEntities}, memory{heapUsedMb, heapCommittedMb, heapMaxMb}}`。按秒的序列最多 60 格、显卡与驱动那几串截到 200 字符；没进世界时不给 `world`，读不到 GL 上下文时不给 `renderer`。模组版本太旧时不认识这个查询：回 `unsupported_operation` 并说清是模组旧 |

- **`game.recipes` 交给模型的是合并后的材料表**：每份配方只留 `id`、`type`、`station`、`result`、`results`、`source` 与 `ingredients`。`ingredients[]` 每项是 `{id, name, count, choices}`（`zh` 有就保留）：可选物品完全相同的格子合并计数，`choices` 是可选种数，大于 1 时另给 `anyOf`（前 3 个名字）。没有 `slots` 只有 `raw` 的模组配方不带 `ingredients`，`raw` 序列化后截到 2000 字符。界面画合成表时自己用 `GameBridge::query()` 取完整格子，不吃这一份。
- **没有游戏连着时回一句明确的错误**：告诉模型此刻游戏未连接、改用已有资料（模组页面、实例里的文件、日志与崩溃信息）。取消时对没回来的调用各送一条 `Cancelled`，取消之后迟到的回包不再交给循环。
- **每次启动游戏一条对话**：`AgentController::sendFromGame(gameSessionKey, instanceId, text, context)` 在这次游戏第一次提问时新建对话（`ensureBlankSession(false)`）并锁到运行中的那个实例（`lockInstanceForHandoff(findInstance(instanceId, false))`），同一局后面的提问接着用；玩家在启动器里切去别的对话时切回游戏那条再发，它已不可用（归档、损坏、加密未解锁）就另起一条；游戏结束后 `forgetGameSession(gameSessionKey)` 忘掉对应关系，对话本身留着。这一局用的是哪条对话记在会话账的 `agentConversation` 一栏（**明文**：对话 id 不是密钥），映射一变就更新（`AgentController::gameSessionMapped` → `LauncherManager::rememberAgentConversation()`）——所以一次游戏里换过对话，账上跟着记最新那一条；重开启动器接回这一局时按它接着用同一条（见下面「重开启动器之后」）。游戏里另起一条对话不出「已新建会话。」那句提示（HUD 输入框那条路照旧出）。现场（版本、加载器、维度、手持物品）写进 `modelContext`，用户气泡里只有玩家问的那句话；模组报的 `ask` 只有维度与手持物品，版本与加载器由 `GameBridge` 从 `hello` 并进去。
- **发不出去要回原因**：`sendFromGame()` 开头先查智能体是否正忙、是否在做图片输入实测、模型接口是否可用（`configurationProblem()`）、提示词是否可用；不能发就返回原因（正忙是「智能体正忙，请稍候再试。」），不建会话、不发消息、不开设置页，`MainWindow::setupGameAsk()` 用 `GameBridge::message()` 把原因发回游戏聊天栏，小方旁也写一行；能发返回空串。
- **追问接得上**：玩家正在看卡片时，那一步写进现场行：`viewing step 2: 标题`（`GameAskController::viewingStep()` → `AgentGameAsk::contextLine()`），模型据此知道「这步没懂」指哪一步；没有摊开的卡片就不写。

限制：`game.*` 只在游戏运行、且模组连上来时答得上来；5 秒没回包按超时报错。`game.perf` 量的是帧时间，不是显卡占用 —— 显卡占用看 `perf.sample`；两者都只在游戏跑着的时候有数据。

### 9.5 联网与固定诊断命令
| 工具 | 下发与审批 | 关键上限 |
| --- | --- | --- |
| `web.search` | 默认下发；`逐项确认` 询问（可本会话放行），`自动审批`/`完全访问` 自动；严格外发逐次确认 | `queries` 1–3 个、各 ≤400 字符，`goal` 一句话；结果 ≤10 条、每条 1200 字；超时 10 s |
| `web.fetch` | 同上；有网址没出现过时，`逐项确认` 单独确认（不给会话放行），`自动审批` 不问也不读、只有这一个网址记成读取失败，同批其余照读 | `urls` 1–5 个，`goal` 可选，`images` 可选（游戏内回答列图片）；每页 8000 字、合计 24000 字；直抓时响应 ≤2 MB、只收文本类 Content-Type、重定向 ≤5 跳；超时 20 s |
| `command.diagnose` | 默认关闭且关闭时不下发；开启后属底线清单，三档都逐次确认 | spec 固定：`java -version`(20 s)、`where java`(15 s)、`ping -n 4 <host>`、`nslookup <host>`、`netstat -ano`、`ipconfig /all`（30 s）；host 只接受 `[A-Za-z0-9.:_-]{1,253}`；输出 ≤256 KB；Job Object 清理进程树 |

#### 联网搜索的做法

- **搜索服务**：各家的地址、密钥位置、请求与解析在 `AgentWebSearch`（纯函数）；`AgentWebTools` 管选哪家、换家、审批、裁长度和取消。设置键 `Agent/WebSearchServices` 是已启用服务的有序清单（逗号分隔，空串 = 全部关掉）；没存过时由旧设置推出：旧键 `Agent/WebSearchProvider` 指定过一家的只有那一家，没选过、但填过 SearXNG 地址的只有 `searxng`，其余是 `exa,parallel`。清单里缺必填密钥、地址无效或认不得的跳过；一家都不剩时搜索直接报「没有可用的搜索服务，请在设置中启用。」，读网页仍由本机直抓。Exa、Parallel 存了密钥就带上，没存走免密钥的公开端点。密钥按服务分开存进 `AgentSecretStore`（id 为 `web-search-<服务>`）。
- **换家**：按玩家排的顺序，密钥无效、额度用尽、连不上都换下一家；失败的服务十分钟内排到最后，搜索与读取分开记。改过一家的密钥或地址就清掉它的冷却和失败状态。失败状态只在内存里，成功一次即清。只试过一家时报这家的原因，试过几家都不行时提示更换搜索服务。
- **没查到**：服务正常但没有结果时，接着问下一家，不记冷却；都没有就说没有找到。
- **读网页**：搜索服务的读取接口 → 本机直抓；一次只能读一个网址的服务，每个网址各发一次请求。直抓认 GBK 家族与 UTF-8。读不到的网址单独走下一级；一页读不了不算这家坏了。`minecraft.wiki` 及其子域不读正文。带令牌的网址不交给搜索服务。
- **网址是否出现过**：每次调用从会话记录现查。算：原样出现在玩家消息、成功的 `web.*` 结果的网址或正文里；自己不带查询串、与见过的去掉查询串后相同。不算：失败的结果、同一次里读取失败的网址、模型自己的话、工具参数、别的工具的结果。它防的是网页里的文字骗模型把信息拼进网址带出去，所以结果里也不回显搜索词。没出现过的网址在「逐项确认」档单独确认、不给会话放行，在「自动审批」档不问也不读、只有这个网址记成读取失败（同批其余照读），全都没出现过时一个请求也不发。
- **结果**：`items[]`（`title`、`url`、`site`、`date`、`kind`、`alsoAt`、`text`）、`independentSites`；`pages[]`（`url`、`title`、`date`、`text`）、`failed[]`。截断处标 `truncated`，都带 `untrusted: true`。联网结果的落盘上限放宽到历史预算的三分之一，小上下文模型仍会落成 artifact；读网页的指针带全部网址与没读到的原因（最多 5 个），联网卡与「网址是否出现过」照它算。
- **取消**：在途请求全部掐断，晚到的回包作废。
- **游戏内图片（`web.fetch` 的 `images` 参数）**：为真时除照旧要正文，另由本机直接取每页 HTML 挑图（`AgentWebPictures`），两边并行，HTML 这一路限时 5 秒，到时没回来当这页没有图。挑图先去掉注释与 `script`/`style`/`noscript`/`template`/`nav`/`header`/`footer`/`aside`，`<img>` 依次取 `data-src`、`data-original`、`data-lazy-src`、`src`，丢掉非 http/https、`.svg`、宽小于 200 或高小于 120、路径含图标或广告词以及重复的图，每页最多 16 张、一次调用合计最多 40 张；说明取图旁最近一段至少 4 个字的文字。整页按图前后最近的文字隔着几个块级标签判归哪边（三分之二以上偏向同一边）；判不出时按顺序再看三样，先有结论的算：图在 `<figure>` 里、带 `<figcaption>` 的使用它那段文字、这张图不参与整页判断；图前紧挨的那一句有「下图」「如下」「下写真」这类指向下方的话的算归前面（只写「如图」不算，至少 2 张且没有相反证据才定），图前那句写着「上图」「above」这类指向上方的话的算相反的证据，图后那一句不算证据；英文的 `below`、`above` 只认说图的写法：前面隔空白紧跟 `image`、`picture`、`photo`、`screenshot`、`shown`、`pictured`、`seen`、`illustrated`、`as`，或者它自己是这句最后一个词；图紧跟在小标题后面算归后面、图后面紧接着下一个小标题算归前面（一边至少 2 张且至少是另一边的两倍才定）；都没有结论时两边各给一段、中间写 `▣`。同一页里说明一模一样的几张图只留最后一张，留下的按它自己的先后。编号是图片网址 SHA-1 的前 6 位十六进制，模型只认编号、拿不到网址。登记图片后先试取每页第一张（与取 HTML 共用这 5 秒），下不到或解不开的页面整页不列图。下载走与 `web.fetch` 直抓同一套地址校验（只认 http/https，本机与内网地址拒绝，重定向每跳重查、最多 5 跳，单张 ≤2 MB，超时 20 秒），按内容解码：以 `<` 起头的直接拒绝，尺寸上限 4096 边长与 1600 万像素，解出来不足 200×120 算失败，长边缩到 1600。图片只放内存（`QCache` 按像素字节计，合计 64 MB，满了自动丢最久没用的），不写硬盘；编号对照表（图片网址 → 编号、站点）留到启动器退出，最后一个游戏退出时清空图片与取图状态，还在途的回来直接丢掉。同一个编号取过一次不重复取：失败的不重试，被挤出缓存的只有它正好是正在显示的那一步时才重新下载。

限制：访问搜索服务与走代理的直抓不做 IP 固定，域名由代理解析。

#### 9.5.1 命令 spec

命令定义编译进程序（`AgentCommandSpecs::all()`），声明可执行文件、固定参数、可选 host、超时；参数不拼 shell 字符串；每次执行审批并显示完整命令行；`command.run`（任意可执行文件）不存在。

#### 9.5.2 JFR 录制（`perf.jfr`）

`src/agent/AgentJfrToolEngine.cpp`。对会话锁定实例**正在运行**的游戏进程录一段 JFR，只取 `jdk.JavaExceptionThrow` 事件，用来找「处理器在白干活」的那类问题（每帧抛几千次异常、画面正常、日志里什么都没有）。

- 四步固定命令：`jcmd <pid> JFR.start name=wtfml settings=default maxsize=64m` → 等 `seconds` → `jcmd <pid> JFR.dump name=wtfml filename=<临时文件>` → `jcmd <pid> JFR.stop name=wtfml` → `jfr print --json --events jdk.JavaExceptionThrow --stack-depth 12 <临时文件>`。进程号来自 `AgentLauncherHost::runningGameProcess()`，`jcmd` / `jfr` 取这一趟用的 Java 旁边的，找不到退回 PATH（`AgentLauncherHost::jfrTools()`）。
- 风险档 `Command`，属底线清单：**三档都逐次确认**；只在设置「允许诊断命令」开着时下发，关着时硬调也当场拒绝。审批卡上写全四步命令行与等待秒数。
- 结果：`{seconds, events{total, javaExceptionThrow}, perSecond, byClass[{class, count}], byThrowSite[{site, count, classes}], classCount, siteCount, truncated, untrusted}`。`site` 是抛异常那一帧 —— 栈里第一个不是 JDK 的帧（`类.方法(行号)`），全是 JDK 帧时退回最外面那一帧；两份计数各给前 20 条。输出超过 32 MB 就掐掉并标 `truncated`。
- 录制文件写在系统临时目录，分析完（成功、失败、取消都算）立刻删；进程号、工具路径与文件路径都不进模型输出。
- 单槽：上一段没结束时再来一发回 `transaction_conflict`；取消交回一条 `Cancelled` 并收掉进程与文件。

### 9.6 证据

工具结果带 `evidence: [{id, kind, source, capturedAt, sha256?, excerpt?}]`，id 从 `E1` 起；最终报告按 id 引用；无证据必须写"无法确认"并说明还需要什么。

### 9.7 游戏内提问（#204）

玩家在游戏里按 `` ` `` 打开聊天栏并按回车输入 `/wtf 问题`，问题经客户端模组与启动器的本机通信（`GameBridge`，只监听 `127.0.0.1` 的随机端口）交给智能体，答案按步显示在 HUD 上。这一回合只答不改：工具表收窄到 `game.*`、`web.*`、`skill.load` 与 `workflow.reportBlocked`（§9.1.1），玩家要求改动时照 `in-game` 手册答「退出游戏后再做」。默认按键：`` ` `` 提问、`;` 上一步、`'` 下一步，可在游戏的按键设置里修改；界面显示的键名用模组 `hello` / `keys` 报来的那一份。

**怎么触发**：点启动（或从 HUD / 完整界面启动）后，启动器按这一趟实例的加载器与 Minecraft 版本挑配套的模组 jar 并带上（`src/launcher/BridgeMod.cpp`：清单与 jar 来自公开仓库 [WTFML-Bridge](https://github.com/Hyperlands/WTFML-Bridge) 的 GitHub Release，文件名 `wtfml-bridge-<加载器>-<Minecraft 版本>-<模组版本>.jar`，加载器取 `fabric` / `forge` / `neoforge`，Quilt 用 Fabric 的那一份）。启动器不往玩家的 `mods` 目录放文件。带上的参数只在 `LaunchController::onStartButtonClicked()` 里 `launchArguments()` 返回之后加：「导出启动脚本」导出的命令与隔离测试启动都不带模组。

**什么条件下带模组**：
- 设置里「游戏内提问」开关打开（`Agent/GameAsk`，默认关）；
- 模型接口已配置可用（与发送前那道闸同一判据 `AgentController::configurationProblem()`）；
- 清单里有这个加载器与 Minecraft 版本对应的一份（键是 `<加载器>-<Minecraft 版本>`，Quilt 用 Fabric 的那一份）。

缺一条就和没有这个功能一样，命令行与环境变量（`WTFML_BRIDGE_PORT` / `WTFML_BRIDGE_TOKEN`）都不变。实例的 `mods` 目录里已经有启用的 `wtfml-bridge-*.jar`（玩家自己装的那一份）时不附带第二份，端口与令牌照常传。

**清单与 jar 从哪儿来**：`BridgeModFetcher`（`src/launcher/BridgeModFetcher.cpp`）走启动器那一份网络管理器，代理是进程级的（见 `net/LauncherProxyFactory`）；重定向用 `NoLessSafeRedirectPolicy`（GitHub 的 Release 会跳到别的主机），内容靠清单里的 SHA-256 与大小把关。清单地址是 `https://github.com/Hyperlands/WTFML-Bridge/releases/latest/download/index.json`，jar 是 `…/releases/download/v<清单的版本>/<文件名>`（跟清单的版本走，不用 latest，免得两次请求之间换了版本）。开关由关改开并保存时（`AgentController::bridgeModRequested()`）、开关开着时启动器启动后（`MainWindow::refreshBridgeModManifest()`），各在后台取一次清单；取不到就用盘上那份，不提示。解析不合格的整份不用，通过才写到 `<模组数据根>/index.json`（`QSaveFile`）。启动那一刻盘上没清单就当场取，那份不在盘上就当场下，清单加 jar 合计最多等 8 秒，等的时候底栏写「正在下载游戏内提问模组…」，取消启动就停下来。清单没拿到（没网、服务器不对、校验不过）算「下不动」，先用盘上同一个加载器的旧版；清单拿到了、里面没有这个键时才什么都不做、也不提示。

**失败时给用户看什么**：`problem` 只取五句短原因之一（`BridgeModFetcher.cpp` 的 `reason*`：连接超时、服务器返回 `%1`、网络连接失败、文件校验未通过、无法写入磁盘），拼进「无法下载游戏内提问模组（%1），本次将照常启动游戏。」。Qt 的英文原文、错误码、HTTP 状态这些细节只写英文日志（`bridge mod: …`），不进提示、不进翻译；`BridgeMod::parseManifest()` / `placeJar()` / `saveManifest()` 的 `problem` 同样是日志用的英文细节。

**缓存校验**：Bridge 的清单与 jar 校验记录由 DPAPI 保护。离线回退时核对制品名与完整 SHA-256，校验失败的缓存跳过。

**首批支持的版本**：Fabric 26.2 / 1.21.1 / 1.20.1、NeoForge 1.21.1、Forge 1.20.1。别的加载器版本在清单里没有对应的那一份，就不带模组。

**界面**（行为见 [HUD](HUD.md)「游戏里」一节）：
- `src/controllers/GameWindowTracker`：每 100 毫秒看一次前台窗口，按进程号（沿父进程链）认回会话，给出游戏画面的逻辑坐标；不记窗口句柄，1.12.2 按 F11 重建窗口也跟得上。被全屏置顶的游戏盖住时用 `SetWindowPos(HWND_TOPMOST, … SWP_NOACTIVATE)` 重新抬上来。
- `src/controllers/GameAskController`：把 `AgentController` 的 `hud*` 信号按回合归到某一次游戏。`gameTurnStarting` 只在 `sendFromGame()` 真要发出时发，之后的回答归这次游戏，直到这一轮收尾或启动器里另发一句；没有这个信号的回合不出卡片。只服务带上了模组的那一趟启动（`GameBridge::hasSession()`，不等模组连上）。
- `src/agent/GameAskDeck`：这次游戏的几份答案怎么翻页、收起，纯状态，只在内存里，游戏结束就清。
- `src/agent/AgentAnswerSteps`：把模型写的 Markdown 切成「结论 + 分步 + 来源」。结论与标题按纯文字画（界面直接画字、不走 Markdown 渲染），所以那里去掉行内记号：反引号、`**`、`*` 去掉只留字（数字两边的 `*` 不算记号，`3*3` 原样留着），Markdown 链接只留链接文字，括号里只有物品编号（`命名空间:路径`：命名空间小写字母开头、路径含小写字母；全角和半角括号都算）时连括号与它前面那段空白一起去掉，不在括号里的编号只去反引号；正文原样留着。`assets/agent/skills/in-game.md` 因此要求写物品名、不写编号，编号只写在 `[[recipe:…]]` 里。
- `ui/GameAskOverlay`：小方与卡片，只画 `GameAskView`。
- `ui/HudScale`：HUD 画多大。屏幕系数、玩家定的百分比、屏幕范围都在这里；设置页滑条与 Ctrl + 滚轮改同一个值，主窗口负责读盘存盘。我们的窗口不拿焦点，Ctrl 按没按着用 `GetAsyncKeyState` 问系统。
- 物品图标由 `GameAskController::setIconLoader()` 注入，主窗口接的是 `ItemIcons`（`src/manage/ItemIcons.hpp`），按前台那个实例的 jar 后台画；没给到的物品写名称。
- 同时开着几个游戏时，`GameBridge::activate()` 让 `game.*` 工具查刚提问的那一个。

**参数与落点**：jar 落在 `AppPaths::localDataRoot()` 下的 `bridge-mod/`，按 Maven 目录摆：`<根>/wtfml/<制品>/<内容哈希前 8 位>/<制品>-<哈希>.jar`（`<制品>` 是不带模组版本的 `wtfml-bridge-<加载器>-<Minecraft 版本>`；已存在、大小一致**且内容哈希相同**才不重写，盘上那份内容变了的会重写；取旧版兜底时内容哈希前 8 位与那一层目录名对不上的也跳过）。Fabric 加 JVM 参数 `-Dfabric.addMods=<jar>`、Quilt 加 `-Dloader.addMods=<jar>`（排在主类之前，已有同名参数并成一条用 `;` 分隔）；Forge 1.20.1 与 NeoForge 1.21.1 在末尾加游戏参数 `--fml.mavenRoots <根> --fml.mods wtfml:<制品>:<哈希>`（已有同名参数用逗号并进去）。路径含中文时照 authlib-injector 的 `-javaagent:` 现有做法：native 分隔符、整条一个参数，不加引号。

**纯原版不带模组**：没有加载器的实例没有对应的那一份，不带模组，也就没有 `/wtf` 与 `game.*` 取数。

**通信只在本机回环**：启动器只监听 `127.0.0.1` 随机端口，每次启动发一条 32 字节十六进制令牌（环境变量 `WTFML_BRIDGE_PORT` / `WTFML_BRIDGE_TOKEN`，不进命令行），会话结束令牌作废并断开；模组主动来连，令牌不对就断开。

**重开启动器之后**：启动器关掉时游戏还在跑的，重开之后由 `LauncherManager::adoptRecordedSessions()` 接回来（见 `docs/FEATURES.md`「重开启动器后接回游戏」）。那一局当初的环境变量表跟着会话账走：`startGame()` 收到的 `extraEnvironment` 用 `TokenStore::protect()`（DPAPI，当前 Windows 用户 + 这台机器）加密后存进 `SessionRecord.environment` 一栏（明文令牌不进账文件、日志与报错；加密失败就不存这一栏，游戏照常启动）。接回时 `LauncherManager` 把它解到会话上（`adoptedEnvironment()`），发 `adoptedSessionRestored`，`MainWindow::restoreGameAsk()` 调 `GameBridge::restoreSession()`：端口与现在听的一样就直接加一个已绑定的槽位，不一样且一个槽位都没有就关掉当前监听改听记录的那个端口（听不上就退回随机端口），已经别的槽位在用就不动现有的 —— 所以一次只监听一个端口，接回之后新启动的游戏也用这一个。恢复成功的会话走和启动时同一条路（`GameAskController::gameStarted()`），小方、步骤卡片、翻页与 `/wtf` 照常；开关关着（`AgentSettings::gameAskEnabled()`）时不恢复，恢复不了也不弹提示，只写一行不带令牌的日志。那一局上次用的对话也在账上（`agentConversation` 一栏，明文，缺了这一栏的旧账照读）：`MainWindow::restoreGameAsk()` 恢复成功之后把它交回 `AgentController::rememberGameSession()`，所以接着问落在同一条对话里；那条对话已经删了、归档了、打不开时照旧另起一条并把新 id 记回账上。接回的进程退出时，`adoptedSessionFinished` 会带回启动目录和账号名。按启动时间更新历史，玩家主动停止按正常结束记。非零退出码视为异常。判断零退出码时，只取本次运行期间写入的实例日志末尾 4 MiB 和实例崩溃报告。已切换目录、发现链接或同一实例有重叠运行的记录时，跳过无法确认归属的文件。累计游玩时长仍不给接回来的会话计（那一段启动器不在场），运行面板那一行照旧写「已运行」。

**多人游戏**：Forge 1.20.1 及更早会把模组名单报给服务器（Fabric、Quilt 与 NeoForge 不报），可在设置里关闭「游戏内提问」；关闭后启动器一条参数、一个环境变量都不加，也不下发 `game.*`。

## 10. MCP（stdio，单独验收）

### 10.1 配置与确认闸

服务器条目：名称、绝对命令、参数数组、工作目录、环境变量**名**、启用开关、三档超时（默认 15/15/120 s，1–300 s）。不自动下载/安装，不把 `npx`/`uvx` 当默认。

- 身份：解析后的绝对路径 + SHA-256 + 大小 + mtime + 卷序列/文件 ID；`configHash` 覆盖命令、参数、工作目录、环境变量名、启用开关与超时。
- 首次启动、配置修改、手动重连都要确认（重连即使没改也要确认）；文件缺失/读不动/算不出身份直接 Blocked；身份或 `configHash` 变化旧确认失效。
- 确认卡展示路径/SHA-256/参数/工作目录/环境变量白名单，并写明「以当前 Windows 用户权限运行」。确认与工具审批相互独立。
- 默认工作目录为智能体数据目录。Windows 子进程仅接收 SystemRoot、PATH 和白名单中的变量，空名单也按这一规则执行。

### 10.2 协议

JSON-RPC 2.0、stdio、换行分隔。`initialize`（提议 `2024-11-05`，以服务器返回为准，低于则报错）→ `notifications/initialized` → `tools/list`（cursor 分页 ≤10 页）→ `tools/call`；支持 `notifications/tools/list_changed`；服务器反向请求只回 `ping`，其它 `-32601`。

上限：单行 8 MB、同时挂起 32、单服务器 200 工具、stdout 垃圾行 50。stdout 只走协议，stderr 进脱敏日志；进程用 Job Object（`KILL_ON_JOB_CLOSE`）管；崩溃/超时/EOF 都让 pending 以错误结束，**不自动重启**。

### 10.3 审批与信任

工具名 `mcp__<serverId>__<tool>`（≤64 字符，非法字符换 `_`，冲突拒绝）。所有 MCP 工具逐次审批，不信任服务器声明的只读注解。结果标 `untrusted`、遮凭据、内联 16 KB 截断；`isError` 映射成工具错误。

### 10.4 测试

`verify_agent --mcp-fake-server` 是假服务器入口（同一可执行文件的隐藏模式），覆盖握手、分页、审批拒绝、异步结果、垃圾行、崩溃不重启、重连确认。

## 11. Skill 与工作流

### 11.1 单一会话与内置 Skill（编译进程序）

只有一种会话定义（`AgentSkillRegistry::builtins()` 中唯一的 `general`，`promptVersion = 14`）。旧会话元数据里记录的 `crash-rescue`、`play`、`inspection`、`upgrade`、`mods` 读回时一律落到 `general`。

工具清单由注册表动态生成：全部内置工具（含 `play.*` 与 `skill.load`）+ 执行控制器的 `workflow.requestBudget` / `workflow.reportBlocked` + `mcp__*`。其中两项按配置决定是否下发：
- `command.diagnose`：仅在设置开启「允许诊断命令」时下发。
- `game.*`（`game.context` / `game.items` / `game.recipes`）：仅在设置开启「游戏内提问」时下发（默认关）。

调用因未配置而未下发的工具时，返回明确原因（未开启诊断命令或未配置联网搜索）。

操作手册拆成 9 个内置 skill，放在 `assets/agent/skills/<id>.md`（资源路径 `:/agent/skills/<id>.md`，按文件名排序生成索引）：

| skill id | 适用场景 |
| --- | --- |
| `crash-rescue` | 游戏崩溃或异常退出后的诊断、修复、验证与回滚 |
| `frame-rate` | 游戏卡顿或掉帧：先量帧时间与处理器 / 显卡占用，再按来源找原因，改完再量一次 |
| `in-game` | 玩家在游戏里提问：只答不改，先用 `game.*` 查游戏里的真实数据，按步给答案 |
| `inspection` | 实例体检与状态排查 |
| `install-resources` | 搜索并安装模组、资源包与光影 |
| `mod-maintenance` | 模组兼容分析、更新、替换与二分定位 |
| `play` | 启动已有实例、搜索并安装新实例或整合包 |
| `repair-plan` | 修复计划格式、`$from` 引用、事务、验证与阻塞上报协议 |
| `upgrade` | 实例升级检查与升级向导说明 |

模型通过 `skill.load({id})` 按需读取 skill 全文（本地只读、三档自动）。同会话内已自动附上或已加载过的 skill 记录在 `AgentRepairState::State::loadedSkills`：再次调用 `skill.load` 返回短提示「前面已附上」而不重复输出全文；摘要压缩后状态块列出 `Loaded skills`，再次调用 `skill.load` 恢复返回全文。

确定场景由启动器自动附上 skill 正文（不占用用户气泡显示，写入用户消息的 `modelContext` 或拼在工具结果截断之后的 `Attached skill:` 段）：

| 触发场景 | 自动附上的 skill | 附着位置 |
| --- | --- | --- |
| 崩溃卡片「使用智能体询问」或任务中心「询问智能体」 | `crash-rescue` + `repair-plan` | 首条用户消息 |
| 文件缺失提示的「询问智能体」（启动前校验、补全失败、完整性报告页；升级失败回滚后也走这一条） | `mod-maintenance` + `upgrade` + `repair-plan` | 首条用户消息 |
| 会话中首次检测到锁定实例真实崩溃 | `crash-rescue` + `repair-plan` | 该工具结果 |
| 回合结束发现更新的崩溃并开启 `new_crash` 新处置 | `crash-rescue` + `repair-plan` | 下一条用户消息 |
| 重开带 `crashKey` 的旧崩溃会话（尚未加载时） | `crash-rescue` + `repair-plan` | 用户消息 |
| 从 HUD 发消息（尚未加载时） | `play`（同时在 `modelContext` 注明 HUD 简短回复要求） | 用户消息 |
| 游戏内提问（`/wtf`、`sendFromGame`，尚未加载时） | `in-game`（同时在 `modelContext` 带上游戏报的现场与正在看的那一步） | 用户消息 |
| 计划提交/修改校验被拒（尚未加载时） | `repair-plan` | 该工具结果 |

工作流完成闸对等价诊断工具按组判定（`AgentWorkflow::equivalentTools`）：`diagnostics.crash` 与 `diagnostics.crashSnapshot` 等价，调用任一个即满足崩溃诊断前置。计划是可选的：任何会话都能 `workflow.submitPlan`，批准一次覆盖计划内除底线 6 项外的写步骤。

### 11.2 常见工作流

- **实例体检 / 升级 / 模组维护 / 安装资源 / 启动游戏**：均在同一会话中按对应 skill 开展。体检：锁定实例 → 启动诊断 → 日志/模组/完整性 → 分级结论 + 证据 + 下一步选项。升级评估：`upgrade.inspect` 只读列出本地已有目标 `targets[]` 与本实例最近升级记录 `recentAttempts[]` → `upgrade.preflight`（本地目标传 `targetId`，原地升级直接传 `gameVersion` + `loader`）算出目标版本下的替换发行版与依赖闭包、点名不可解的模组与前置和可选方案 → 解释风险（被精确前置锁改选的那几行按 `pinnedBy` 说明原因），执行一律打开现有升级向导，预览会按预检结果回写并锁定发行版。模组维护：列清单 → `mods.analyzeCompatibility` 读声明查加载器/版本/缺前置/重复 → 需要逐文件哈希时 `mods.verifyFiles` → `repair.begin` → 在工作区启停/备份，或用 `mods.installFix` 按平台记录换掉损坏/不兼容的文件 → `repair.diff`/`repair.verify` → 提交或回滚；核心文件损坏走 `instance.repairCore`，说不清是哪几个模组时用 `mods.bisect` 在工作区二分。安装与启动游戏直接调用 `resources.*` 或 `play.*`。
- **崩溃急救**：`diagnostics.crashSnapshot` 拿环境、阶段、异常链与命中规则（需要行号时再 `logs.search`，原文走 `crash.readFull`）→ 按 `matchedRules`、嫌疑的 role/置信度与证据决定下一步（类型清单在知识库，不写进提示词，也不猜具体模组）→ 计划 → `repair.begin` 建事务 → 逐步执行（事务内写工作区、失败即停）→ `repair.verify` 在隔离工作区验证 → `repair.finish(commit/rollback)` → 报告写回退方式与未解决项。结构化字段（`rootCause`、`status`、`evidenceIds`）随 `workflow.finish` 或受阻时的 `workflow.reportBlocked`（`status` 为 `needs_user`）参数提交；给用户的最终回复用自然语言简短总结，不输出 JSON。权限档为「自动审批」或「完全访问」时，隔离副本里的写步骤与测试启动自动放行、验证失败自动回滚；世界问题只在副本世界验证，不打开源存档。
- **选择关联目标**：页眉菜单搜索当前游戏目录的客户端和服务端，最多显示八行，长列表可滚动。最近启动的目标在前。同名客户端与服务端按类型分别锁定，服务端关联随会话保存。
- **服务端崩溃转发**：点击「询问智能体」后，按本次崩溃开启或复用会话，关联服务端并直接发送摘要。服务端使用日志和崩溃快照诊断工具。
- **崩溃卡片转发**和任务详情共用 `CrashReportController::requestAgentHandoff()`。选对话前及实际发送前检查启动目录和实例，缺少目录标识的历史仅供查看。重启后取任务摘要，同一次崩溃在本次运行内可按实例与 `crashKey` 找回对话。交接失败保留重试入口。
- **使用已有对话或新建对话**仅列出未绑定或已绑定相同客户端实例的对话，取消后返回上一级。接收前再次核对实例锁，成功后附上 `crash-rescue` 和 `repair-plan`。智能体忙碌、目标不存在或锁定失败时停止交接。
- **文件缺失提示转发**：启动前校验失败的「无法启动」提示、补全失败的「文件未补齐」提示与完整性报告页都有一颗「询问智能体」（`AgentController::askAboutMissingFiles()`）：另起一条会话、锁住出问题的实例、首条用户消息附上 `mod-maintenance` + `repair-plan` 并直接开工。转发的是**全部**缺失文件信息（`MissingFilesContext::build()`：完整性结论与逐条问题、这一批补全失败的全部作业与原因），界面上那句提示只列前 8 条问题、前 10 条失败路径；下载地址不转发。正文超过输入预算的四分之一时整份存成模型可读 artifact，用户消息里留摘要与 id，模型用 `artifact.read` 分页读。

### 11.2.1 修复协议（模型侧契约，写在 `assets/agent/skills/repair-plan.md`）

字段名与顺序是契约，不靠模型猜：`workflow.submitPlan({goal≤1000, steps[{tool, arguments, reason, verify?, rollback?}]})`；`arguments` 不叫 `args`；`tool` 用点号规范名；写类计划里 `repair.begin` 必须是第一步执行步；至少一个修复步 + 一个只读验证步（或 `verify: true`）；步数不限。

启动期、加载器、核心库、类路径或根因未知的失败，开事务前先跑 pre-flight：`loader.verify`、`instance.integrity`、`instance.classpath` 三项都过才允许 `repair.begin`；规则已经点名根因（`HEAP_OOM`、`JAVA_VERSION_MISMATCH`、`DUPLICATE_MOD`、`CONFIG_PARSE_ERROR`）的修复直接开事务。核心或加载器缺失按 `instance.repairCore` → `loader.inspect` → `loader.install` → `loader.attach`（不同版本）的阶梯修，报 `blocked` 必带 `requiredCapability`；对同一版本执行 `loader.attach` 不会产生改动，重建档案先安装其他版本再 attach。`diagnostics.crashSnapshot` 已含 `fabricResolution`（`problems` / `fixLine` / `requiredMods`）时直接进计划，不再重复 `mods.analyzeCompatibility` / `mods.dependencyGraph` / `artifact.search`。工具结论冲突时先说冲突与启动结果证实的一方；`instance.integrity` 的 `profile.unknown` 读成「未核对」；未验证因果不写进根因；越界改动（升加载器、整份替换版本档案）在计划里单列并写回退代价。

校验失败只给一次自动纠错；再失败就要求改走 `workflow.finish`。事务规则（唯一活动事务、`workspaceId`、提交前核对哈希、失败回滚）、追加预算、阻塞上报、续跑与硬错误封口都写在 `assets/agent/skills/repair-plan.md` 里。

报告维度分开写：根因、实际改动、验证里程碑、仍然禁用/未升级/未恢复的部分、回退方式、未验证场景。

### 11.3 工作流状态机

```
Collect → AwaitPlanApproval → Execute*（计划内的步骤一次批准覆盖）→ Verify → Report
                    ↘ 用户拒绝 → Collect        ↘ 某步失败 → Failed（非 play.* 写工具全锁；amendPlan 重开计划，rollback 收尾）
                                                 ↘ 可重试失败 → 原地重发同一步（最多 2 次）；用户拒绝/策略阻断 → halted（步号不动）
```

- `workflow.submitPlan`：结构化 `{goal(≤500), steps[{tool, arguments, reason(≤300), verify}]}`；本地校验工具在清单内、参数过 schema、至少一个修复步与一个验证步（验证步必须只读）。计划卡带 `confirmEachTime`，按步标出执行时还会单独确认的那几步（`AgentApprovalPolicy::alwaysConfirm()`）。校验失败的说明里写清是哪一步、哪个字段，缺 `goal` 时把整份参数模板给出来，缺验证步时说明两种写法（`verify: true` 或直接用 `repair.verify` / `instance.testLaunch`）并给出含 `transactionId` `$from` 的可复制 `repair.verify` 模板（#304），未知工具名列出最近的 3 个合法内部名与点号写法提示；同时若未加载 `repair-plan` 则在结果末尾自动附上。
- `workflow.amendPlan`：任意一步失败之后改计划，只换**还没执行**的步骤（`{planSteps[同 submitPlan 的步骤形状], reason?}`）。已执行的步数、那些步的结果、证据与活动事务都不动；改完回 `AwaitPlanApproval`（`完全访问` 档下自动通过），步号从停下的地方继续；成功结果带 `startIndex`（0-based 已执行步数）与 `executedSteps`。`workflow.submitPlan` 与它共用同一套步骤校验（`AgentWorkflow::validateSteps()`）与计划卡（`AgentWorkflowEngine::planCard()`）；引用越界时附上已完成步数、本次剩余起始索引、合法范围和改写后的完整 `{"$from":"…"}` 示例。缺验证步时，实例有活动事务就自动补一步 `repair.verify`（`transactionId` 引用原 `repair.begin` 步），否则报错附可复制的修正模板；剩余步骤全为回滚收尾（`repair.finish`/`repair.recover` 且 `action: rollback`）时不补验证步，执行完毕退回 `Collect`。只能在计划已批准且阶段在 Execute / Verify / Failed 时改；不能改时回 `missing_required_context` 并带 `canAmendPlan: false`（#304）。计划步骤省略 `workspaceId` / `transactionId` 且前面有 `repair.begin` 时通过校验，执行期自动注入。
- 计划按数组顺序执行。批准计划覆盖计划内的写步骤：工具名与**整份参数对象**（`$from` 换成真值后）都对得上，这一步就不再逐次确认，结果照常记步；对不上、不是当前这一步、或步数已用尽，按当前权限档判定，也不推进步号。底线 6 项（见 §9.2）与敏感读即使在计划内也逐次确认。计划处于 `Failed` 阶段时，`play.*` 工具不受写工具闸门拦截。
- 记账（`AgentWorkflow::recordResult()`）：`Pending` / `ApprovalRequired` 不动步号与阶段（结果从别的出口回来再记）；`Cancelled` / `Blocked` 记成 halted（`statusJson` 带 `haltedSteps` / `haltedReason`），不推进步号也不转 `Failed`；可重试的失败（`transaction_conflict`、工作区登记失效、`network_error`、`timeout`）不转 `Failed`，同一步最多原地重发 2 次，第 3 次才转 `Failed`。步骤的 `rollback` 字段解析时保留（`AgentWorkflowEngine::stepsFrom()`），计划 JSON、计划预览与计划卡都带它。
- `workflow.finish`：`report(≤8000)` + 可选 `unresolved(≤2000)`、`rootCause`、`status`、`evidenceIds`；本地核对计划已批准、每步有结果、跑过验证步、必需工具碰过、至少一条证据；缺一项拒绝，失败过不能报完成；计划还有未执行步骤时列出已完成与还差的步骤。模型自报的 `status` 只能往保守方向收（原值记 `claimedStatus`），受阻一律 `needs_user`，未达验证里程碑降为 `fixed_unverified`；`evidenceIds` 保持引擎收集列表，模型传入的核对后拆成 `citedEvidenceIds` 与 `unknownEvidenceIds`。

### 11.4 核心提示词

提示词与知识分三层：常驻系统提示在 `assets/agent/prompts/core.md`，按需操作手册在 `assets/agent/skills/<id>.md`，诊断知识（崩溃签名、规则 id、置信度、建议验证、里程碑）在 `assets/agent/knowledge/*.json`。`compaction.md` 仅用于摘要压缩请求，不进主对话前缀。提示词不背崩溃类型表，只引用清单里存在的工具。

`AgentPromptLibrary::composeCore()` 从 Qt 资源 `:/agent/prompts/core.md` 加载常驻段，空行后拼上 `AgentSkillLibrary::indexText()` 生成的 skill 索引；`AgentSkill.cpp` 只留唯一的 `general` 定义、工具白名单和 `promptVersion`。资源缺失、为空、不是 UTF-8 或超过预算时提示词不可用，发送前报错，不回退成空提示。这些校验针对编译进程序的资源，原文不翻译（行尾 `// i18n-ignore`）；界面上由控制器给兜底文案（「智能体提示词不可用，请重启启动器后再试。」），细节写进启动器日志。

| 预算 | 上限 |
| --- | --- |
| `core.md` | 7 KB |
| 单个 skill 文件 | 10 KB |
| 常驻组合（`core.md` + skill 索引） | 8 KB |

超预算的规则进知识库或工具。三个上限只在 `src/agent/AgentPromptLibrary.cpp` 的常量里（`kMaxCoreBytes` / `kMaxSkillBytes` / `kMaxResidentBytes`），`tools/check-agent-release.ps1` 从那里读，不另存一份；占用达到预算九成时守卫打警告、不判失败，超过才判失败，同一份守卫还核对提示词里没有知识库签名。`verify_agent` 核对组合大小与工具引用有效性。

`core.md` 约定全局执行原则：按玩家最近一条消息的语言回复（无自然语言时跟界面语言）；有工具与权限直接完成，不把手动点菜单当结果；遵守执行控制器的 schema、预算、去重与封口提示；所有结论引用证据 id（`web.*` 不返回证据 id，改为给页面链接），不猜测、不索要凭据；来源不一致时说清各家说法与采信哪边，只列用到的来源，回答长度跟着问题走，没读到的内容只在会改变答案时才说；写文件/模组/设置前先确认已加载 `repair-plan` 并在唯一修复事务工作区内操作，不直接打开源存档；需要确认或被拒绝时严格遵守边界；明显切换无关问题时调 `workflow.startNewIncident`。崩溃急救的报告状态（`fixed_verified` / `fixed_unverified` / `mitigated` / `not_fixed` / `needs_user`）与细则写在 `assets/agent/skills/crash-rescue.md` 和 `repair-plan.md` 中。

工具描述与参数 schema 在各自引擎的 `specs()` 里（文件工具 `AgentToolRegistry.cpp`、启动器 `AgentLauncherTools.cpp`、工作流 `AgentWorkflowEngine.cpp`、skill 加载 `AgentSkillToolEngine.cpp`、联网 `AgentWebTools.cpp`、命令 `AgentCommandTools.cpp`、模组与二分 `AgentModToolEngine.cpp`、启动游戏 `AgentPlayToolEngine.cpp`）。系统提示作为 `messages` 第一条发出，role 按 `systemRole` 适配；控制器每轮只追加一行「当前工作流状态（本地记账，不要复述给用户）：…」。提示词是模型输入，不是界面文案，不包 `tr()`。

## 12. 防御性约束与上限

- 外部输入（模型 JSON/SSE、MCP、会话 JSON、工具参数、文件/日志/网页）全部按不可信解析，有大小/深度/条目/长度上限；解析失败返回错误，不抛异常穿过边界。
- 路径只用"实例 id + 相对路径"接口；覆盖/删除必须有哈希或对象身份；并发替换当可捕获错误处理。
- 异步请求带 requestId + sessionId + generation；删除会话前先取消；不用嵌套事件循环；关窗有界退出。
- 密钥、令牌、密码、Cookie 不进日志/会话/错误/导出；外发按 D11。

| 项 | 上限 |
| --- | --- |
| 用户单条消息 / assistant 单条 | 64 KB / 512 KB |
| 单次 API 响应 / SSE 单行 | 16 MB / 1 MB |
| 单条工具参数 / 单条工具内联结果 | 64 KB / 16 KB |
| 单会话正文 / 消息条数 / 快照 | 8 MB / 2000 条 / 3 份 |
| 单轮工具步数 / 单会话总数 | **不设上限**（`Config` 里两个字段默认 0 = 不限）；总数跨回合、跨重启按会话累计，只用于显示与审计。同一用户回合内，最近 3 次实际执行的只读工具可按相同参数复用成功结果（`data.reusedRepeat=true`）。写入和测试启动会清除旧结果并实际执行，仍受常规计划与授权约束。连续 3 轮工具请求都只复用旧结果时停止本轮。配了上限时，命中终止条件先走一次不带工具的收尾轮（§8.2）。 |
| 重试 / 模型请求总时长 | 2 次 / 10 分钟（可取消） |
| 工具超时 | 文件 30 s、MCP 120 s、命令 60 s、联网 20 s |
| 测试启动 | 1–600 s，观察 0–60 s，重复 1–3 次；工作区记录/日志在本地 |
| 崩溃快照 / 崩溃报告全文 | 报告 8 MB、输出 16 KB（全文 24 KB）；规则命中 ≤8、嫌疑 ≤8；置信度 ≤0.95 |
| 日志检索 | 搜索 ≤200 条 / 结果 ≤24 KB 字符 / 扫描 6 s；按行读取 ≤500 行 / 256 KB |
| 模组兼容 / 校验 | 2000 个文件、本地 60 s；平台每批 100 个哈希、总 180 s；单文件哈希 512 MB |
| 模组修复 / 核心修复 | 单文件 100 MB、单事务 500 MB、≤10 个文件；核心修复 10 min |
| 依赖感知二分 | 默认 8 次、最多 20 次启动；默认 45 min；每次启动 10–600 s；连续 3 次启动失败就停 |
| 事务工作区自动授权 | 不设时效与启动次数；权限档 ≥ `auto` 时常开；事务结束不清授权只清事务绑定 |
| 修复事务 | 范围 5 类；基线文件 ≤20000 个；范围总大小按实测批预算（省略 `diskBudgetMb` 时自动批 1.25 倍、不低于 512 MB，自动上限 8 GB、硬上限 32 GB）；实例整体 ≤16 GB、工作区卷剩余 ≥ 实例大小 + 1 GB；单实例同时 1 个活动事务；提交备份在 `versions/.wtfml/cache/backups/files/<id>`（`trigger=repair.commit`），上限取「不低于 512 MB 的本次事务预算」 |
| `perf.sample` | `seconds` 1–60（默认 10），每 500 毫秒一拍；单槽，同时只采一次；结果按秒的序列最多 60 格 |
| `game.perf` | `seconds` 1–60（默认 10）；序列最多 60 格；显卡与驱动那几串截到 200 字符；等回包 5 秒 |
| `perf.jfr` | `seconds` 1–60（默认 10）；`jfr print` 输出 ≤32 MB；两份计数各前 20 条；四步各自超时 20 / 30 / 20 / 120 秒 |
| `server.overview` | `server.properties` 读 ≤256 KB；日志只扫末尾 4 MB；白名单 11 个键 |
| 目录列表 / `fs.read` / `fs.write` | 2000 项 / 256 KB（最大 1 MB）/ 1 MB |
| 归档只读检查 | 条目数 ≤20000；单条目解压后 ≤32 MB；压缩比 ≤200；`fs.listArchive` 一页 ≤500 条；`fs.readArchiveEntry` 一页 ≤256 KB；读盘原因报告 ≤256 KB、内联 ≤16 KB |
| artifact 单会话配额 | 64 MB（按会话目录密文总字节；0 表示不限，只在测试里用） |
| 修复病例库 | ≤200 条、每条 ≤12 个动作标签与 ≤12 条路径明细；症状键 ≤160 字符；默认关闭 |
| MCP 单行 / 命令输出 | 8 MB / 256 KB |

## 13. 测试

### 13.1 入口

```powershell
./build/verification-mingw13/tests/verify_agent.exe            # 核心域（CTest wtfml.core-agent）
./build/verification-mingw13/tests/ui_check/ui_check_agent.exe # 页面（wtfml.ui-agent）
./build/verification-mingw13/tests/mw_check/mw_check_agent.exe # 真主窗口（wtfml.main-window-agent）
pwsh tools/check-agent-release.ps1                             # 发布检查（CTest wtfml.agent-release，CI repo-rules 也跑）
```

不联网、不写真实用户目录；每个用例独立 `QTemporaryDir` + 隔离 QSettings；`AgentPaths` 用 `wtfml.testAgentDataDir` 重定向。

### 13.2 覆盖

- 协议与客户端：SSE/分块边界、适配枚举、错误体保留、重试/取消、本地假服务器。
- 会话与凭据：元数据/正文往返、损坏隔离、快照、整会话加密、Credential Manager + DPAPI 后备、脱敏。
- 游戏内帧时间（`game.perf`）：schema 与作用域、秒数越界、默认 10 秒、按秒序列截到 60 格、显卡串截到 200 字符、证据与摘要、老模组不认识查询时回 `unsupported_operation`。
- JFR 录制（`perf.jfr`）：计数纯函数（只数异常事件、按类与抛出点计数、全 JDK 帧时退回最外帧、解析失败回空）、schema 与作用域、底线清单、诊断命令开关、没锁实例 / 游戏没在跑 / 找不到 jcmd 的回绝、审批卡内容与拒绝、四步顺序与结果、录制文件用完即删、启录 / 导出 / 打印失败的收尾、单槽与取消。
- 游戏内提问那一回合的工具表：可用性按 `allowedInGameTurn()` 逐条判、不可用清单按组合并、复合引擎的工具表与硬调拒绝（`scope=in-game`、`unsupported_operation`）、执行控制器自己那两个工具只留下报阻塞且硬调追加预算当场拒绝。
- 运行中进程取样与服务端概况：`perf.sample` 的 schema、作用域、参数越界、宿主未接入、没锁实例、游戏没在跑、打不开进程、单槽冲突、采样期间不并发、正常一趟经 sink 回来、中断与取消；摘要纯函数（平均/峰值/最低、按秒序列、显卡读不到、一拍都没有）；`server.overview` 的 schema、服务端/客户端会话的作用域、白名单键与其余键计数、`Can't keep up` 计数与最后一次的毫秒/刻数、`mods/` 与 `plugins/` 计数、JVM 参数与备注的路径遮挡、密码与种子不进输出、宿主不支持与服务端不在时的错误码。
- 工具与安全：路径攻击矩阵、句柄级校验、三档权限与底线清单审批矩阵、D11 边界表、artifact 分离、实例锁、备份生命周期、诊断投影、工作流闸门、MCP 协议/确认闸/假服务器、联网地址策略（假传输）、诊断命令、测试启动参数/审批/里程碑、工作区登记与清理、事务基线/差异/设置增量/审批、崩溃规则加载与坏规则跳过、崩溃报告解析、嫌疑角色与置信度、mixin 配置归属、日志行索引与按行读取、模组声明解析、兼容性判定（加载器/版本/缺前置/重复/损坏/平台结论）、修复工具的审批与失败不改工作区、二分的缩减/依赖保留/组合冲突/不可复现/不一致/预算与工作区恢复、常驻提示词与 9 个内置 skill（预算、无崩溃签名、工具引用有效性、`skill.load` 与自动附上）、事务工作区自动授权与完全访问「已自动执行」卡及 4 类还原路径。
- UI/集成：页面几何与状态、输入框权限档下拉与中英单行菜单、工具卡/审批卡/「已自动执行」卡及重开顺序锚点、MCP 管理器接线、实例目录日志/崩溃报告读取。
- 性能基线：2000 条会话读写/加密、上下文投影、智能体页 2000 条消息（只摆末尾 200 条，数字见 perf-notes）。
- 会话与配额：单会话工具调用总数（跨回合累计、切会话带过来的计数、超限不执行）、artifact 单会话配额（写到上限就停、已写内容仍可读、0 表示不限）。
- 联网会话放行：审批卡给出「本会话允许」、同一 host 不再逐次确认、换 host 与换会话仍要审批。
- 日志字段投影：启动参数的账户字段、MAC、SID、硬件标识字段、点名账户名的整词替换与短名字豁免。
- 修复病例库：默认关闭时空转、落盘与读回、同键合并计数、本地排序、结果更新、键与条数上限。
- 端到端回归夹具：`AgentRescueRegressionTests` 与 `wtfml_agent_rescue_eval --self-check` 覆盖 CASE-1（旧崩溃报告 + 缺失 Forge 核心库/profile + `repair.verify` 失败摘要与 artifact + 空变更 `repair.core`）与 CASE-2（双源搜索、求解已装约束、CurseForge 安装、EMF 自动替换 ETF、重复安装幂等、`amendPlan` 省略上下文执行）。
- `play.*` 与 HUD 跟随：7 个工具的 schema 与上限、`play.instances` 不带路径、`play.launch` 未知或正在安装的 id 回 `InstanceUnavailable`、`play.install` 参数校验/确认卡/完全访问自动执行与删除撤销、整合包版本缓存不出现在返回给模型的 JSON 里；装完自动启动（成功启动一次，失败与取消不启动，同一任务重复终态只启动一次）；HUD 跟随智能体页当前会话、不可用会话回退并提示「已新建对话。」、换会话清浮层、终态续接同一会话、离页或切换窗口不取消运行中的回合。
- 游戏内提问（#204）：`GameBridge` 的握手/令牌/提问/动作/查询回包与超时（真回环连接）、答案切分（流式半截、围栏代码块、第一个 `###` 之前的合成表标记）、`game.*` 三个只读工具的 schema 与截断、配方合并成材料表与 `raw` 截断、取消后迟到的回包不再交给循环、WTFML Bridge 模组清单的解析（protocol、文件名与键对不上、带路径的名字、64 位哈希、大小边界、不是 JSON 都整份不用）与落盘、按清单在本机假服务器上取清单与下 jar（大小与哈希对不上不落盘、地址跳转照样取）、查盘命中就不联网、同大小但内容不对的落点重写、旧版兜底跳过写坏的那一份、`mods` 里自己装了一份的判定、开关默认关、失败只给五句短原因之一、fabric/quilt/forge/neoforge 的参数拼接与同名参数并入、真窗口里一次游戏一条对话并锁运行中的实例（正忙与没配接口时回原因、不发送）。
- 操作报告工具：列表字段与 `kind` / `instanceId` / `limit` 过滤、非 UUID 的 `reportId` 与路径参数直接拒、合法但盘上没有的 id 回 `not_found`、本机绝对路径换成 `<path>`、超过 16 KB 的原因报告落 artifact、未完成项只回前 50 条并给总数、逐项确认档的批准与拒绝。
- 归档只读检查：条目表与 `limit` / `offset` / `nextOffset` 分页、读出 `pack.mcmeta` 正文、二进制条目与高压缩比条目拒读、条目名带 `..` 或绝对路径拒读、实例外路径拒读、不是 zip 的文件说清原因、`fs.read` 撞上 zip 时指到归档工具、逐项确认档的批准。

### 13.3 待人工验证（核心）

真机/真网/真实例能做的、自动化覆盖不到的部分：

| # | 项 | 期望 |
| --- | --- | --- |
| A1 | 真实模型服务：流式、工具调用、401/429/断网、代理、TLS 错误 | 每类错误有人话与下一步，不伪造成功 |
| A2 | 真实实例：锁定 A 后主页切 B、体检、崩溃急救计划/拒绝/跳步/失败锁写 | 只操作锁定实例；失败后写工具全锁 |
| A3 | 配置写与回退、模组启停、备份创建/恢复、来源会话删除后恢复 | 可拒绝、可回退，备份在 `owner=agent` 下 |
| A4 | 真实 MCP（Node/Python）：首次启动、改配置、替换可执行文件、重连、崩溃清理 | 每次都确认；无孤儿进程 |
| A5 | 真实联网：私网/多 A 记录/重定向到内网、代理与假 IP（198.18.x）、证书主机名不匹配；大陆直连能否连上 Exa 与 Parallel | 内网一律拒绝；两家都连不上时提示更换搜索服务 |
| A6 | 真实诊断命令：默认关闭、审批、取消/超时后进程树清理 | 无孤儿进程，输出截断可见 |
| A7 | 凭据与会话：Credential Manager 主路径、DPAPI 后备、换 Windows 用户后解密失败 | 明确报错，不静默当空会话 |
| A8 | 发布物在干净机器启动；高 DPI 与读屏基础检查 | 智能体页可打开、无重叠、关键控件有名称 |
| A9 | 真机 1.20.1：`instance.testLaunch` 到主菜单、崩溃复现、超时；源实例文件哈希不变 | 工作区隔离、无孤儿进程、日志可读 |
| A10 | 真机 1.20.1：`repair.begin` → 工作区改模组/配置 → `repair.verify` → commit/rollback；提交前手改源文件 | 回滚后源文件哈希恢复；源文件被改时拒绝提交；提交中断可恢复 |
| A11 | 真机 120 模组整合包：`mods.bisect` 在 12 次启动内定位已知问题模组；双模组冲突报 `pair`；取消后无孤儿进程、工作区恢复基线 | 必需前置始终启用；不误报 `not_found` |
| A12 | 真实模型 + Mixin 夹具：先调 `diagnostics.crashSnapshot` 再决定是否二分；按需加载对应 skill | 不直接提交“禁用日志里第一个模组”；结论引用证据 |
| A13 | 真机在「自动审批」与「完全访问」档下跑「禁用模组 → 测试启动 → 提交」：「自动审批」只提交弹卡，「完全访问」自动提交并出可还原的「已自动执行」卡；底线 6 项（如改 `args.extraJvm`）三档都逐次确认；验证失败自动回滚；取消/超时/关窗停进程并留审计 | 审计文件完整；事务只动工作区；卡片可还原 |
| G1B | 文件工具复测：脱敏变体、凭据文件识别、artifact 文案与取回边界、重启后审批作废、提交阶段删除；真实路径、junction、长路径；真实文件系统竞争与占用。补测方法见 [ACCEPTANCE_LOG](../archive/ACCEPTANCE_LOG.md)「G1B 修复后须复测」 | 脱敏内容不外泄；旧审批不自动执行；越界与竞争时阻断并报错 |
| N1 | 网络错误矩阵：401/403、429、断网（首字节前与流开始后）、重定向、TLS 证书错误、代理、400 错误体。逐项清单见 ACCEPTANCE_LOG「待网络环境复核」 | 每类错误有人话与下一步；3xx 不跟随，key 不发到新 host；已收内容保留 |

限制：A1–A10 需要真机与真实账号/服务，记录写进 [ACCEPTANCE_LOG](../archive/ACCEPTANCE_LOG.md)（一行：日期｜做了什么｜结论｜意外发现）。

### 13.4 开发与验收口径

- 一次一个条目，一提交一件事，测试通过再进下一条；遇到架构限制先写清原因与影响，不靠提示词绕过程序缺陷。
- 工具返回 `Ok` 不等于游戏已修好；求解器给出方案不等于已执行；执行成功不等于已验证。三者分开报。
- 不靠猜版本号、猜路径、猜下载地址完成修复；缺证据就回 `missing_required_context`。
- 缓存结论必须有请求级 `usage` 与前缀 diff 两组数据支撑，否则只记「未确认」。

## 14. 现状、未覆盖与剩余计划

已实现：聊天底座、文件工具、启动器工具、工作流、stdio MCP、联网与固定诊断命令、运行中进程取样（`perf.sample`）、游戏内帧时间（`game.perf`）、JFR 异常计数（`perf.jfr`）与服务端概况（`server.overview`）、单一会话与 9 个按需 skill、三档权限与「已自动执行」撤销卡、隔离测试启动、修复事务、崩溃快照与日志检索、模组兼容与文件修复、依赖感知二分、事务工作区自动授权、资源搜索与安装、`play.*` 启动/安装游戏工具、游戏内提问（`game.*` 与启动时自动带上模组）与 HUD 跟随当前会话、发布检查脚本。核心计数与最近一次自动化结果见 [TEST_RUN_HISTORY](../archive/TEST_RUN_HISTORY.md)，Stage 5 的交付与代码位置见 [AGENT_AUTONOMY](../dev/AGENT_AUTONOMY.md)。

### 14.1 自主修复能力与缺口

闭环已覆盖"诊断 → 计划 → 事务 → 隔离验证 → 提交/回滚 → 报告"，模组侧还能读声明、按平台修文件、自动二分。仍按故障类型看：

| 故障 | 现有能力 | 缺口 |
| --- | --- | --- |
| Java 版本不匹配 | `java.list`、`settings.set` 改 Java 或自动选择；`instance.testLaunch` 可在工作区验证；`repair.*` 可提交/回滚 | 测试启动不自动下载 Java；提交后不在原件自动验证 |
| OOM | `diagnostics.crashSnapshot` 区分堆、Metaspace、Direct Buffer 与 native thread 并给不同建议（Metaspace 给 `report_blocked`，不加内存）；`memory.suggest`、`settings.set` 改 Xmx/Xms；可测试启动验证；可事务提交 | `memory.suggest` 仍只按堆内存给数；不判断 native 模块归属 |
| 缺模组前置 | `mods.analyzeCompatibility` 读声明与已装依赖图，指出缺的 mod id 和是否只有停用文件；`mods.installFix` 按平台记录补齐必需前置 | 嵌套 JAR 只读声明里写明的 `jars[].file`（深度 2），不扫整包、不管运行时才注入的隐藏依赖 |
| Mod 版本冲突 | `mods.analyzeCompatibility` 对照实例的游戏/加载器/Java 范围与平台记录；`mods.installFix` 换掉不兼容的文件 | 没有社区兼容矩阵，不做多模组组合验证（S5.5 二分） |
| Mod 文件损坏 | `mods.verifyFiles` 查 zip 结构/大小/SHA-1；平台按哈希找回候选；`mods.installFix` 下进工作区 | `instance.integrity` 仍不覆盖 `mods/` |
| 配置文件错误 | `fs.read` / `fs.write` 白名单 | 不解析配置结构，只能靠备份整体回退 |
| Mixin 冲突 | `diagnostics.crashSnapshot` 给异常链、mixin 配置归属候选；`mods.bisect` 可在工作区自动二分定位到责任模组（含组合冲突） | 二分不修复；确认不一致时回 `inconclusive` |
| 游戏库文件损坏 | `instance.repairCore` 走 `VersionManager::repairVersionFiles()` 重下客户端 jar、库和资源索引 | 共享库不保留旧副本，不能回到旧版本 |
| 显卡 / Native 崩溃 | `diagnostics.crashSnapshot` 认 `hs_err_pid` 与 `EXCEPTION_ACCESS_VIOLATION`，与内存/模组问题分开报；可测试启动复现 | 不解析 native 模块归属，不改驱动或渲染后端 |
| 世界 / 存档崩溃 | 有限的崩溃诊断；可复制世界到工作区用 `quickPlay` 验证；可在副本里二分 | 事务不提交世界/存档，也不做原件提交后验证 |

Stage 5 的八个阶段与 P2 修复病例库（默认关闭，见 §9.4.3 与 §12）已实现，交付与代码位置见 [AGENT_AUTONOMY](../dev/AGENT_AUTONOMY.md)。剩余工作主要是人工验收项（见 §13.3）。

未覆盖：

| 项 | 状态 |
| --- | --- |
| 模组平台哈希认领（CurseForge） | 哈希认领仍只走 Modrinth；CurseForge 走显式 `source=curseforge` 查询版本与下载，不按名称/slug 猜项目 |
| 二分的不一致判定 | 确认阶段出现不一致最多加跑一轮，仍不一致回 `inconclusive`；不做统计意义上的 flaky 概率 |
| 二分时的世界 | 只按工作区 `quickPlay` 可选进副本世界；不验证存档一致性，也不判断世界崩溃与模组的归属 |
| 真实模型的 skill 加载与诊断验收 | 工具与提示词在本地断言，真实模型是否先诊断后动手见 A12 |
| 权限档与事务自动授权的真机行为 | 本地夹具覆盖三档范围/审计/自动回滚/还原卡；真实游戏里的端到端流程与关窗清理见 A13 |
| `mods.installFix` 的补丁式回滚 | 失败时只撤销本次复制的文件；已完成的事务由 `repair.finish` 回滚 |
| 病例库的跨实例迁移 | 存在本机一份，不按实例/游戏版本分桶，也不合并不同版本的统计；换机器带走需要手动拷 `agent/repair-cases/` |
| 病例库对模型的影响 | 只作为 `priorCases` 提示，不改变工具判据、不自动重放历史动作 |
| 日志字段投影的边界 | 只认固定形态（启动参数名、MAC、SID、几个硬件标识字段、本机账户名）；显卡/驱动/音频型号保留作证据，自造字段名不处理 |
| 长会话窗口 | 只保留末尾 200 条视图，更早的点按钮补一页；搜索/跳转到窗口外消息未做 |
| Brave/Tavily、HTTP/SSE MCP、`command.run` | 已移出计划 |
| 高 DPI/读屏/长路径/换用户解密/视觉套件 | 人工项，见 §13.3 |

人工验收项见 §13.3。剩余计划只在 [ROADMAP](../ROADMAP.md) 维护；结构改造（D1–D13）与可靠性、智能化两批已交付，写在本文 §8.0 / §9.2 / §9.4.1 / §9.4.2 / §9.4.8，原来按 4.1 智能化 / 4.2 缓存与 Token / 4.3 提示词与回归集排的条目留在 [ROADMAP_ARCHIVE_20261201](../archive/ROADMAP_ARCHIVE_20261201.md)。
