# LDI → 四川 MTC / 治超 协议转义（镜像）

> 落地日期：2026-12-14 | 状态：**代码与 EIDE 登记已完成，台架待主会话执行** | 开关形式：源文件排除 / 包含（与 ETC 桥 **三选一**）

## 1. 需求背景

费显由 **LDI** 驱动（网口）。现场另有设备挂在 **RS485 / RS232**（纯监听），分别只能解析：

- **四川 MTC** `7B` 帧族（方案二，见 `app_sc_mtc_proto_parse.c`）；
- **四川治超** `FF` 定长帧 + BCC（见 `app_sc_ol_proto_parse.c`）。

需求：LDI 命令**成功执行**后，把业务内容翻译为对应省份帧，从 **RS485 + RS232 双口同发**（单向、不等应答）。与现有 **LDI → 四川 ETC**（`doc/20`）并列，**构建期三选一**，共用同一组 5 个钩子名（`app_ldi_etc_*`）。

明确不做：**E9 VMS 不镜像**；LDI 应答与屏显逻辑不变。

## 2. 接入层级与数据流

```
LDI 帧 (网口) → app_ldi_cmd.c
                    ↓ 成功路径
            app_ldi_device.c（E6/E7/E8）
                    ↓ app_ldi_etc_display/clear/lamp/alarm（heartbeat 仅 ETC 桥有输出）
            app_ldi_mtc_bridge.c 或 app_ldi_ol_bridge.c（组帧）
                    ↓ app_channel_get(RS485/RS232) + channel_send()
            双口同发 → 总线监听设备
```

钩子仅在**成功路径**调用；无显示驱动时 E6 失败，钩子不会被调用（N1）。

## 3. 模块与工厂 ID

| 源文件 | 工厂 0x0E 协议 ID | `present` 符号 |
|---|---|---|
| `app_ldi_etc_bridge.c` | 0x03 | `app_ldi_etc_bridge_present` |
| `app_ldi_mtc_bridge.c` | 0x04 | `app_ldi_mtc_bridge_present` |
| `app_ldi_ol_bridge.c` | 0x05 | `app_ldi_ol_bridge_present` |

通道掩码均为 **0x0003**（RS485 + RS232）。

## 4. MTC 映射（`7B` 帧族）

| LDI 事件 | MTC 出站帧 |
|---|---|
| E6 全屏显示成功 | `7B 34 <text> 7D` |
| E6 第 1~6 行显示成功 | `7B 33 <行号 ASCII> <text> 7D`，行号 = `0x30 + row`（`0x31`~`0x36`） |
| E6 清屏 / KeepTime 到期清屏 | `7B 35 7D` |
| E7 / E8 | **无输出** |
| 周期心跳 | **无输出** |
| E9 VMS | **不镜像** |

### 4.1 文本过滤与截断

- GBK 扫描；单字节 `0x7D`（`}`）丢弃；双字节（首字节 ≥ `0x81`）若尾字节为 `0x7D` 则整字丢弃；缺尾字节丢弃首字节。
- `0x7B` / `0x0A` / `0x0D` **不特殊处理**（LDI 侧已将 `_` 改为 `0x0A`）。
- 单行文本 ≤ **70B**、全屏 ≤ **71B**（帧总长 ≤ **74B**，对齐 MTC 队列 `SC_MTC_PAYLOAD_MAX`）。
- 放不下整字则停止；过滤后长度 0 **不发帧**。
- 栈缓冲 `uint8_t frame[74]`。

### 4.2 字节示例

| 场景 | 出站字节 |
|---|---|
| 全屏 `123` | `7B 34 31 32 33 7D` |
| 第 3 行 `AB` | `7B 33 33 41 42 7D` |
| 清屏 | `7B 35 7D` |

## 5. 治超映射（`FF` 帧）

帧形：`FF` + len（含头尾总长）+ cmd + bright + data + BCC + `FF`。
**BCC** = 从首 `FF` 到 data 末字节逐字节异或（**不含** BCC 字节与尾 `FF`）。

| LDI 事件 | 出站帧（示例） |
|---|---|
| E6 全屏 | cmd=`0x80`，bright=`0xFF`，data=原文（**保留 0x0A**，不过滤 0x7D） |
| E6 第 1~6 行 | cmd=`0x80+row`（`0x81`~`0x86`），bright=`0xFF`，data **固定 28B**（`0x0A`→`0x20`，不足 `0x20` 补齐） |
| E6 清屏 | `FF 07 94 00 00 6C FF` |
| E7 绿 01 | `FF 07 99 00 01 60 FF` |
| E7 红 02 | `FF 07 99 00 00 61 FF` |
| E7 黄 03 | **同红灯**（裁决：`99 00`） |
| E8 报警开 | `FF 07 98 00 01 61 FF` |
| E8 报警关 | `FF 07 98 00 00 60 FF` |
| E8 KeepTime 到期 | **不补发关帧**（O9） |
| 心跳 | **无输出** |
| E9 VMS | **不镜像** |

### 5.1 全屏长度与波特率

- `app_uart_baud_get()`：**9600** → data ≤ **85B**；**115200** → data ≤ **128B**（LDI 文本上限）。
- len 字段 = data_len + 6。
- 超长按 GBK 边界截断。
- 栈缓冲 `uint8_t frame[255]`。

### 5.2 字节示例

| 场景 | 出站字节 |
|---|---|
| 全屏 `123` | `FF 09 80 FF 31 32 33 B9 FF`（BCC = `0xFF^0x09^0x80^0xFF^0x31^0x32^0x33` = `0xB9`） |
| 第 2 行 `AB` | `FF 22 82 FF 41 42` + 26×`20` + `A3 FF`（34B，BCC=`0xA3`） |
| 清屏 | `FF 07 94 00 00 6C FF` |

## 6. EIDE 三选一切换

三个源文件均在 `virtualFolder` → `Application` 列表中登记：

- `Application/Src/app_ldi_etc_bridge.c`（**默认编入**）
- `Application/Src/app_ldi_mtc_bridge.c`（**默认排除**，`Base`/`Debug` excludeList）
- `Application/Src/app_ldi_ol_bridge.c`（同上）

**每次只能编入其中一个桥文件**；同编两个及以上 → 链接 `multiple definition of app_ldi_etc_*`。

### 6.1 切到 MTC 桥

1. 当前 target 加入排除：`<virtual_root>/Application/app_ldi_etc_bridge.c`
2. 取消排除：`<virtual_root>/Application/app_ldi_mtc_bridge.c`
3. 保持：`<virtual_root>/Application/app_ldi_ol_bridge.c` 仍在排除表
4. **编入 LDI** + **编入四川 MTC 协议目录**（保证串口启动；`{` 帧族与其它省互斥，勿与多个 `{` 族同编 unless `STD_ALL_PROTO`）
5. `EIDE: Reload Project` → Build

### 6.2 切到治超桥

1. 排除 ETC 桥与 MTC 桥（虚拟路径 `<virtual_root>/Application/app_ldi_etc_bridge.c`、`.../app_ldi_mtc_bridge.c`）
2. 取消排除 `<virtual_root>/Application/app_ldi_ol_bridge.c`
3. 编入 LDI + **四川治超协议目录**
4. Reload → Build

### 6.3 恢复默认（ETC 桥）

1. 取消排除 `<virtual_root>/Application/app_ldi_etc_bridge.c`
2. 排除 `<virtual_root>/Application/app_ldi_mtc_bridge.c` 与 `<virtual_root>/Application/app_ldi_ol_bridge.c`
3. Reload → Build

## 7. 依赖与限制

- 发送路径同 doc/20：`channel_send` → `pl_uart_send`（中断 + 互斥），双口顺序发、忽略返回值。
- MTC 桥无灯控/报警/心跳；治超桥无心跳；E7 黄灯发红灯帧。
- 未编入对应 **SC 协议模块** 时串口可能未启动 → 无输出（N1）。
- 工厂 **0x0E** 仅 `present==1` 的镜像模块出现对应 ID（0x04/0x05）。

## 8. 台架验证矩阵（主代理执行，本子任务未跑）

### ETC 回归（默认配置，R1~R4）

心跳 `0A 08 0D`；E6 显示/清屏；0x0E 含 0x03、不含 0x04/0x05。

### MTC（M1~M11）

M1 全屏 `123` → `7B 34 31 32 33 7D`；M2 第 3 行 `AB` → `7B 33 33 41 42 7D`；M3 行号 `31`~`36`；M4 清屏 `7B 35 7D`；M5 KeepTime 清屏；M6 `_`→`0A`；M7 含 `7D` 不出现在帧内；M8 超长不劈字、帧 ≤74B；M9 E7/E8 无输出；M10 无心跳；M11 0x0E 含 0x04。

### 治超（O1~O14）

O1 全屏 `123`；O2 第 2 行 cmd 82、28B 数据；O3 清屏 `FF 07 94 00 00 6C FF`；O4~O8 灯与报警字节如 §5 表格；O9 到期不补关；O10 单行 `_`→`20`；O11 截断不劈字；O12 115200 全屏 128B / 9600 截断 85B；O13 无心跳；O14 0x0E 含 0x05。

### 链接与其它（L1~L3, N1~N2）

L1/L2 两桥同编链接失败；L3 恢复默认 ETC 不变；N1 无显示驱动无输出；N2 E9 不镜像。

## 9. 构建验收记录（2026-12-14，EIDE Debug）

| 配置 | 结果 | FLASH | RAM | CCMRAM |
|---|---|---|---|---|
| 默认 ETC，MTC/OL 排除 | 成功 | 273536 | 127864 | 23644 |
| MTC 桥，ETC 排除 | 成功 | 273432 | 127864 | 23644 |
| OL 桥 | 成功 | 273848 | 127864 | 23644 |
| ETC + MTC 同编 | **链接失败** | — | — | — |
| 恢复默认 | 成功 | 273536 | 127864 | 23644 |

互斥首个错误：`multiple definition of \`app_ldi_etc_display\``（`app_ldi_mtc_bridge.c` vs `app_ldi_etc_bridge.c`）。

默认 `Project_STD.objlist`：含 `app_ldi_etc_bridge.o`，不含 `app_ldi_mtc_bridge.o` / `app_ldi_ol_bridge.o`。

段判据：CCMRAM ≤ 65536、RAM 域 ≤ 131072 — **通过**。
