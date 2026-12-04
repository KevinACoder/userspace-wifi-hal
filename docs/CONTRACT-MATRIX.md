# mac80211 契约矩阵（STA / AP / MON 三模式）

本文件是"三模式同等地位"的机器可查定义。每一行是一个**向下入口**（平台 → 驱动 /
mac80211 → 驱动），三列是 vif 类型：

- ✅ 已实现，且当前版本的构建/运行路径真实经过它（`ops-census` 能计数）；
- 🟡 已实现并随当前版本镜像构建，尚未在板端门里跑出证据；
- ❌ 缺失；
- **N/A** 平台语义里该模式不存在，或该语义由平台自己拥有；必须写理由。

比对方式：daemon 在 SIGUSR1/退出时打印 `ops-census: <name>=<n>`（每个入口一行，
`components/uwifi-hal/linuxkpi/linuxkpi_80211.c` 的 `lkpi_ops_calls[]`）。门把
下表某模式标 ✅/🟡 的行与打印值对照：应达入口 `n >= 1`，不达的行必须能说明原因。

> 更新纪律：改了入口/语义就改这张表；表里写 ✅ 而 census 为 0，按 FAIL 处理。

## 1. 接口与队列生命周期

| 入口（census 名） | STA | AP | MON | 说明 |
|---|---|---|---|---|
| `start` / `stop` | ✅ | ✅ | ✅ | netlink START/STOP → `lkpi80211_drv_start/stop` |
| `config_channel` | ✅ | ✅ | ✅ | SET_CHANNEL/SCAN_CHAN |
| `chanctx_use` / `chanctx_release` | ✅ | ✅ | ✅ | emulated chanctx |
| `scan_start` / `scan_complete` | ✅ | N/A | N/A | AP/MON 不发起扫描（DFS/CAC 未做） |
| `has_hw_scan` / `hw_scan` / `hw_scan_cancel` | ✅ | N/A | N/A | rtw88 无 hw_scan，走软件扫描回退 |
| `filter` | ✅ | ✅ | ✅ | MON 走 accept-other-BSS（AAP） |
| `set_monitor` | N/A | N/A | ✅ | 只对 MON 有意义 |
| `vif_add` / `vif_remove` | ✅ | ✅ | ✅ | |
| `start_ap` / `stop_ap` | N/A | ✅ | N/A | 由内核 **APCFG/AP_STOP** 事件驱动（v4），不再由 knob 重放；2026-12-02 板端：`ap_run=2`、`start_ap rc=0 ssid_len=13 intval=100 dtim=1`（hostapd 真值） |
| `conf_tx` | N/A | ✅ | N/A | APCFG 携带真实 EDCA（hostapd/WME）；STA 用驱动默认值，理由记此。板端 census `conf_tx=32` |
| `bss_changed` | ✅ | ✅ | N/A | STA 由 BSS 事件；AP 由 APCFG；MON 的 BSS 事件被平台抑制。板端 BSS_CHANGED_BEACON 经此把 rsvd-page 下载走通 |
| `set_tim` | N/A | ❌(理由) | N/A | TIM 由 net80211 在 beacon 里维护；TIM 变化经 BEACON 模板事件带给驱动，故驱动侧 set_tim 不建（矩阵按 N/A 记录，但**入口仍缺 dispatcher**，作为已知差异保留） |
| `key` | ✅ | N/A | N/A | FreeBSD 路径的 CCMP 由 net80211 软件加密（`ieee80211_crypto_encap`），平台不做硬件 offload，故驱动 `set_key` 不在该路径（mac80211 语义下同样 N/A）。板端 census `key=0` 符合此判断 |

## 2. 数据面

| 入口（census 名） | STA | AP | MON | 说明 |
|---|---|---|---|---|
| `tx`（驱动 .tx） | ✅ | ✅ | ✅ | 管理帧/无队列帧的 mac80211 回退路径 |
| `txq`（`lkpi80211_tx` → txq 引擎） | ✅ | ✅ | N/A | v4 起桥对所有帧调用接口选择；数据帧进 per-TID txq、驱动 `wake_tx_queue` 排空。板端 census `txq=887`/`tx=838`。**OpenBSD cdev 端口例外**：该传输上队列路由每帧多出毫秒级等待（实测，入口语句本身是微秒级），默认只有管理帧走 `txq`，数据帧走 `tx`（`UWIFI_TXQ_DATA_DEFAULT=0`，`UWIFI_BRIDGE_TXQ_DATA=1` 可切回）；开 A-MPDU 时必须回到本行语义 |
| `ampdu_action` | ✅ | ✅ | N/A | v4 起由 BA 事件驱动（START/OPERATIONAL/STOP/RX_*）；NAK 无驱动动作。板端 census `ampdu_action=21`，空口见 AP 发起的 ADDBA（见 run README §5.3） |
| 每帧 `IEEE80211_TX_CTL_AMPDU` | 🟡 | 🟡 | N/A | 来自平台 `M_AMPDU_MPDU` → `UWIFI_TX_F_AMPDU` |
| `ieee80211_start_tx_ba_session`（驱动发起 BA） | 🟡 | 🟡 | N/A | 经 `lkpi80211_set_ba_cbs` → `BA_START` 命令 → `ieee80211_ampdu_request()`；绕过 net80211 的 pps 阈值（BE=64 pps 正是 AP 49 fps 过不去的那道门） |
| `ieee80211_stop_tx_ba_cb_irqsafe` | 🟡 | 🟡 | N/A | 驱动侧 stop 确认；平台已停，不复发命令 |
| `ieee80211_beacon_get_tim` / `beacon_get` | N/A | ✅ | N/A | 返回平台（net80211）构建的模板；`lkpi80211_beacon_set()` 存。板端 beacon_tpl/BSS_CHANGED_BEACON 路径跑通；首版指纹含 per-frame 序号导致每周期重发，已修（hash 从 offset 32 起） |
| `ieee80211_proberesp_get` / `pspoll_get` / `nullfunc_get` | STA: `nullfunc_get` 已有 / AP、MON: N/A | — | — | AP 的 rsvd-page 只注册 `RSVD_BEACON`（`rtw_add_rsvd_page_bcn`），probe-resp 模板无调用者，按 N/A 记录 |
| RX（`lkpi80211_rx*`） | ✅ | ✅ | ✅ | radiotap 由内核侧 `if_uwifi` 提供 |
| monitor 注入（TX） | — | — | N/A | **平台禁止**：net80211 `ieee80211_output.c:779` 对 monitor vap 的 raw TX 返回 ENETDOWN；当前版本不做非上游注入能力 |

## 3. 站点/接入点记录

| 入口（census 名） | STA | AP | MON | 说明 |
|---|---|---|---|---|
| `sta_add` / `sta_caps` / `sta_assoc` / `sta_authorized` | ✅ | ✅ | N/A | STA 的对端是 AP；AP 的每个客户端一条。OpenBSD cdev 端口由 wire v2 的 `STA_ADD`（rates/HT caps/MCS/AID）驱动，节点来自内核 net80211 |
| `sta_deauthorized` / `sta_remove` / `sta_free` | ✅ | ✅ | N/A | |
| 每 STA/TID BA 镜像 | ✅ | ✅ | N/A | `ampdu_action` 阶梯 + `RTW_TXQ_AMPDU`；STA_REMOVE/AP_STOP 时补发 STOP 事件（内核 `uwifi_evt_ba_stop_all`） |

## 4. 契约与协议

| 项 | 状态 | 说明 |
|---|---|---|
| cdev 协议（OpenBSD） | ✅ v2 | `STA_ADD`/`STA_REMOVE` 事件与 `struct uwifi_cdev_sta`；ATTACH 双侧校验版本 |
| genl 协议 | ✅ v4 | 新 TX flag `AMPDU`、attr `TID`、事件 `BA/APCFG/AP_STOP/BEACON`、命令 `BA_START` |
| 版本校验 | ✅ | 内核 `uwifi_genl_attach` 比对 `genlmsghdr.version`，不匹配 `EPROTO` 拒绝（netlink 核心不做这层检查） |
| op census | ✅ | `lkpi80211_ops_census_dump()`，SIGUSR1/退出打印 |
| 芯片维度 | ✅ | 矩阵按角色定义，与芯片正交：USB ID/固件/`hw_spec` 由 `port/posix/uwifi_chip.c` 的 registry 选择，驱动 .ops 契约不随芯片变化。加芯片只加 registry 行、构建对象与固件；`REG-8821CU` 门负责证明第一颗芯片行为不变 |
| 主机侧契约测试 | ❌ | 计划里的 `tests/host/shim_semantics`（txq 顺序/BA 阶梯/beacon 模板/版本拒绝）**尚未写**；当前有 `stack_ops` 向量与 `chip_registry` 表测试 |
| `docs/GATES.md` 新门登记 | 🟡 | CONTRACT-1/AP-10/AP-11/MON-5G 已在当前版本 run README §2 登记；仓库 GATES.md 待补（第二 radio 门已登记） |

## 4.1 已知观察（2026-12-02 板端 boot 1）

- 桥 `ba_no_sta=48`：48 个 BA 事件找不到用户态站点记录（疑似节点释放后的 RX_STOP 或 BSS
  节点事件），未归类；后续工作定位后或修、或记 N/A。
- 桥 `ampdu_tx=0` 与内核 `ampdu_marked=0`：ping 级流量下平台没有给数据帧置
  `M_AMPDU_MPDU`（`ieee80211_output` 的 `do_ampdu` 条件），驱动侧 AGG_EN 此时只能来自
  txq/`ampdu_action` 镜像，需要吞吐臂观察（见 run README §5.4）。

## 5. 模式等同性的机器检查

1. 三模式各一次冷启动，`ops-census` 里本表该模式标 ✅/🟡 的入口 `n >= 1`。
2. 任一入口为 0 且本表未标 N/A → 该模式 FAIL；若表本身错，先改表并写原因。
3. 负向：旧协议 daemon + 新模块（及反向）attach 必须失败并打印 `protocol N, kernel expects 4`。

## 6. 当前版本未完成（后续工作接手）

- 主机侧 shim 契约测试（`tests/host/shim_semantics.c`）与 genl v4 编解码向量。
- `set_tim` dispatcher（若后续需要让驱动参与 TIM 时机；当前 TIM 走 beacon 模板）。
- monitor 5 GHz 门、monitor 注入（平台能力问题，需另立能力/ADR）。
- 完整门跑（CONTRACT-1 / AP-10 / AP-11 / MON-B / REG-B）：当前版本只做到构建与单板验证。