/**
 * @file    app_tcp_server.c
 * @brief   TCP 服务器通道 — 串行单客户端服务循环
 *
 * 单连接任务循环：bind → listen → accept → 服务该客户端（recv 循环）
 * → 客户端断开 → 回 accept 下一客户端。
 *
 * UAF 根治：通道实例为文件级 static 单实例，生命周期内注册一次、
 * 注销仅在服务循环退出时；ch 指针恒定，dispatch 侧 app_channel_get
 * 回验兜底；不得退化为「每客户端一 conn 任务」的并发派生模式。
 *
 * 发送模型：accepted 连接设 send_timeout（TCP_SRV_SEND_TIMEOUT_MS）与
 * recv 轮询超时（TCP_SRV_RECV_POLL_MS）。tcp_send 全程持发送互斥量，
 * 用 netconn_write_partly 在总预算内写完整帧；写不完（含部分写入——字节流
 * 里已留下残帧，连接不可再用）只置断链标志并返回 -1，close/delete 统一
 * 由服务线程在互斥量内完成。设了 send_timeout 后 netconn_write 没有
 * bytes_written 形参、必返回 ERR_VAL，发送路径必须走 netconn_write_partly。
 */

#include "app_tcp_server.h"

#include "FreeRTOS.h"
#include "app_dispatch.h"
#include "pl_net_adapt.h"
#include "lwip/ip.h"

#define TCP_SERVER_PORT 9528

/* ---- 发送 / 接收超时（accepted 连接）----
 * TCP_SRV_SEND_TIMEOUT_MS：单次 tcp_send 的应用层总预算（ms）。连接设了
 *   send_timeout 后，netconn_write 无 bytes_written 形参必返回 ERR_VAL，
 *   发送只能走 netconn_write_partly；预算内写不完整帧即判对端停读，
 *   置断链标志、由服务线程统一 close/delete。
 * TCP_SRV_RECV_POLL_MS：netconn_recv 的轮询超时（ms）。服务线程在每批
 *   收包处理后或 recv 轮询超时时检查断链标志，发送侧判死的连接不会被
 *   持续入向流量挡住 teardown，不再永久占住 accept 循环。 */
#define TCP_SRV_SEND_TIMEOUT_MS 5000
#define TCP_SRV_RECV_POLL_MS    500
/* teardown 时 netconn_close 专用的短发送超时（ms）。连接已被判定不可用
 * （对端消失/发送写不完整），close 仍会尝试把 FIN/残留数据刷出；沿用 5s
 * 发送预算会让服务线程在 teardown 阻塞约 5s，期间无法回到 accept 服务
 * 新连接。这里单独缩短，close 失败即 delete，代价可接受。 */
#define TCP_SRV_CLOSE_TIMEOUT_MS 200

/* ---- TCP keepalive（accepted 连接；参数对齐 app_tcp_client.c 口径）----
 * 必需性：本通道是「accept → 阻塞 netconn_recv 服务单一客户端 → 断开 → 回 accept」
 * 的串行单客户端循环，对端「不发 FIN 就消失」（拔网线 / 交换机瞬断 / 进程被杀）
 * 时若无 keepalive，该连接在本板永远 ESTABLISHED、netconn_recv 永远阻塞 →
 * **服务循环被永久占死**：其后新连接由 LwIP 内核完成握手却永远等不到应用层
 * accept/recv → 发数据零反应。
 * 加 keepalive 后由 LwIP 慢定时器（tcp_slowtmr，500ms 周期）探测空闲连接：
 *   对端仍在 → 回 ACK，连接保持；对端已消失 → keep_cnt 次探测无响应后 abort →
 *   netconn_recv 返回非 ERR_OK → 循环回 accept，死连接自愈（≈16s）。
 * 参数与 app_tcp_client.c 一致（10s / 2s / 3 次）。 */
__STATIC_INLINE void tcp_server_keepaliveinit(struct netconn *conn)
{
    if (conn == NULL || conn->pcb.tcp == NULL)
        return;
    ip_set_option(conn->pcb.tcp, SOF_KEEPALIVE);
    conn->pcb.tcp->keep_idle  = 10000;
    conn->pcb.tcp->keep_intvl = 2000;
    conn->pcb.tcp->keep_cnt   = 3;
}

/* ---- 发送互斥量 / 断链标志（文件级，随静态单实例通道）----
 * 发送互斥量：tcp_send 的调用方跨线程（ldi_tx_task、dispatch 线程里各协议的
 * channel_send），互斥量把同一 conn 的发送串行化（并发写会触发 ERR_INPROGRESS），
 * 同时保证服务线程 close/delete 时没有发送仍在使用该 conn。
 * 锁序：发送互斥量 → LwIP 核心锁（netconn_write_partly / close / delete 内部取
 * 核心锁）；tcp_send 持锁期间不得等待服务线程，服务线程也不在持核心锁时取本锁。
 * 断链标志：tcp_send 判定连接不可用后置位；服务线程在每批收包处理后或
 * recv 轮询超时时读取，置位即 break 走统一的 teardown 路径。 */
static osMutexId_t       s_tcp_tx_mutex;
static volatile uint8_t  s_tcp_link_down;

/* ---- TCP 通道虚表：send = netconn_write_partly（机制见文件头）----
 * 持锁；conn 为空或已判断链直接拒绝。循环 netconn_write_partly 直到写完整帧、
 * 累计耗时超 TCP_SRV_SEND_TIMEOUT_MS，或返回非 ERR_OK/ERR_WOULDBLOCK 的错误。
 * 未写完整（含部分写入：字节流里已留下残帧）就置断链标志返回 -1；这里不调用
 * netconn_close/delete，也不读 pcb 字段，teardown 统一由服务线程做。 */
static int32_t tcp_send(channel_t *ch, const uint8_t *data, uint16_t len)
{
    tcp_server_channel_t *tcp = container_of(ch, tcp_server_channel_t, me);

    if (s_tcp_tx_mutex == NULL)
        return -1;
    if (osMutexAcquire(s_tcp_tx_mutex, osWaitForever) != osOK)
        return -1;

    struct netconn *conn = (struct netconn *)tcp->conn;
    if (conn == NULL || s_tcp_link_down) {
        osMutexRelease(s_tcp_tx_mutex);
        return -1;
    }

    uint32_t t_start       = sys_now();
    uint16_t written_total = 0;
    for (;;) {
        size_t written = 0;
        err_t err      = netconn_write_partly(conn, data + written_total,
                                              (size_t)(len - written_total),
                                              NETCONN_COPY, &written);
        written_total += (uint16_t)written;
        if (written_total >= len)
            break;
        if (err != ERR_OK && err != ERR_WOULDBLOCK)
            break;
        if ((uint32_t)(sys_now() - t_start) >= TCP_SRV_SEND_TIMEOUT_MS)
            break;
        if (written == 0)
            osDelay(2); /* 本轮零进展（零窗口）：让出 CPU，限速到预算耗尽 */
    }

    if (written_total >= len) {
        osMutexRelease(s_tcp_tx_mutex);
        return (int32_t)len;
    }
    /* 未写完整：字节流已留残帧，该连接不可再用 */
    s_tcp_link_down = 1;
    osMutexRelease(s_tcp_tx_mutex);
    return -1;
}

const ch_ops_t tcp_ch_ops = {.send = tcp_send};

/* ---- 通道元数据模板 ---- */
channel_t g_tcp_server_channel_tmpl = {
    .ch_id = CH_ID_TCP_SERVER,
    .ops   = &tcp_ch_ops,
};

/* ---- 文件级 static 单实例通道（UAF 根治）：
 * 每客户端不再新建实例/任务，ch 指针生命周期恒定；
 * 已注销的旧通知由 dispatch 侧 app_channel_get 回验丢弃。 */
static tcp_server_channel_t s_tcp_ch;

/* ---- 配置接口 ---- */
static uint16_t g_port = TCP_SERVER_PORT;

void app_tcp_server_set_port(uint16_t port)
{ g_port = port; }
uint16_t app_tcp_server_get_port(void)
{ return g_port; }

/* 诊断计数（J-Link 可读）：定位连接被 RST / 重绑失败的成因 */
volatile int32_t  g_tcps_last_exit;   /**< 最近一次 conn 退出 err（lwIP err_t） */
volatile uint32_t g_tcps_exit_count;  /**< conn 退出次数 */
volatile int32_t  g_tcps_accept_err;  /**< 最近一次 accept 错误 */
volatile uint32_t g_tcps_bind_fail;   /**< bind 失败次数 */

osThreadId_t tcp_server_task_handle;
const osThreadAttr_t tcp_server_task_attr = {
    .name       = "tcp_server_task",
    .stack_size = 512 * 4, /* 1KB→2KB：fuzz 大块数据+dispatch 深度下防栈溢出 */
    .priority   = osPriorityNormal,
};

/* ---- 通道生命周期 ---- */
static void tcp_channel_init(tcp_server_channel_t *self, void *conn, channel_t *tmpl)
{
    self->me       = *tmpl;
    self->me.state = CH_STATE_UP;
    self->conn     = conn;
    app_channel_register(CH_ID_TCP_SERVER, &self->me);
}

static void tcp_channel_deinit(tcp_server_channel_t *self)
{
    self->me.ops   = nullptr; /* 防止 send 路径访问即将释放的 netconn */
    self->me.state = CH_STATE_DOWN;
    app_channel_register(CH_ID_TCP_SERVER, nullptr);
}

/* ================================================================
 *  服务任务: bind → listen → accept → 服务客户端 → 断开 → 回 accept
 * ================================================================ */

void tcp_server_task(void *argument)
{
    (void)argument;

    /* 发送互斥量：通道为静态单实例，整个任务生命周期只创建一次；
     * 失败按本任务既有资源失败风格延时重试（不进入 accept 循环）。 */
    while (s_tcp_tx_mutex == NULL) {
        const osMutexAttr_t tx_mutex_attr = {.name     = "tcp_srv_tx_lock",
                                             .attr_bits = osMutexPrioInherit};
        s_tcp_tx_mutex = osMutexNew(&tx_mutex_attr);
        if (s_tcp_tx_mutex == NULL)
            osDelay(500);
    }

    for (;;) {
        struct netconn *conn = netconn_new(NETCONN_TCP);
        if (conn == NULL) {
            /* 池耗尽（MEMP_NUM_NETCONN=8）→ 500ms 后重试（控制流不变）：
             * 表现为上位机连接超时/失败（listener 建不起来）。 */
            osDelay(500);
            continue;
        }
        /* SO_REUSEADDR：客户端断开后其连接在服务器侧进入 TIME_WAIT
         * （本地端口 = 监听口），未开复用时监听口重绑会持续失败
         * （ERR_USE，最长 ~2*MSL），期间新连接被 RST —— 现场形态正是
         * "ping 通、9528 连不上"。 */
        ip_set_option(conn->pcb.tcp, SOF_REUSEADDR);
        err_t err = netconn_bind(conn, IP_ADDR_ANY, g_port);
        if (err != ERR_OK) {
            g_tcps_bind_fail++;
            netconn_delete(conn);
            osDelay(500);
            continue;
        }
        netconn_listen(conn);

        /* 串行单客户端服务循环：同一 listener 反复 accept */
        for (;;) {
            struct netconn *newconn = NULL;
            err                     = netconn_accept(conn, &newconn);
            if (err != ERR_OK || newconn == NULL) {
                /* 瞬时错误（内存压力）重试 accept，不拆 listener —— 拆了重绑
                 * 会因 TIME_WAIT 进入长时间 bind 失败窗口（新连接被拒）。 */
                if (err == ERR_MEM || err == ERR_TIMEOUT) {
                    osDelay(10);
                    continue;
                }
                g_tcps_accept_err = (int32_t)err;
                osDelay(500);
                break;
            }

            /* keepalive：半开/孤儿连接自愈（16s 内探测到对端消失 → 回 accept），
             * 防止服务循环被不可达客户端永久占死（成因见文件头）。 */
            tcp_server_keepaliveinit(newconn);

            /* 发送超时 / recv 轮询超时（含义见 TCP_SRV_SEND_TIMEOUT_MS 定义）；
             * 新客户端接入前清掉上一连接的断链标志。 */
            netconn_set_sendtimeout(newconn, TCP_SRV_SEND_TIMEOUT_MS);
            netconn_set_recvtimeout(newconn, TCP_SRV_RECV_POLL_MS);
            s_tcp_link_down = 0;

            /* 服务该客户端直至断开。
             * 在发送锁内发布通道（ops/conn/register）：与 teardown 的注销 +
             * close/delete 互斥，避免 channel_send 看到 ops 已可见但 conn
             * 尚未写入的半初始化窗口。 */
            if (osMutexAcquire(s_tcp_tx_mutex, osWaitForever) == osOK) {
                tcp_channel_init(&s_tcp_ch, newconn, &g_tcp_server_channel_tmpl);
                osMutexRelease(s_tcp_tx_mutex);
            }

            channel_t *ch = &s_tcp_ch.me;
            struct netbuf *buf;
            void *data;
            uint16_t len;
            err_t recv_err;

            for (;;) {
                recv_err = netconn_recv(newconn, &buf);
                if (recv_err == ERR_OK) {
                    do {
                        netbuf_data(buf, &data, &len);
                        /* 长度判据 = `len > 0`：TCP 单字节分片（如 `7B` 与其余字节
                         * 分开到达）必须入调度——按 `len > 1` 丢弃会在 RB 头部留下
                         * 永远凑不齐的残帧（帧头残缺/尾部错位）；单字节分片交给 probe
                         * 链按 1 字节重同步语义处理（与 UDP 路径口径一致）。 */
                        if (len > 0) {
                            app_channel_dispatch(ch, (uint8_t *)data, len);
                        }
                    } while (netbuf_next(buf) >= 0);
                    netbuf_delete(buf);
                    /* 每批收包处理后检查断链标志：对端持续发数据却不读回包时
                     * recv 不会超时，不能只靠 ERR_TIMEOUT 分支发现。 */
                    if (s_tcp_link_down)
                        break;
                    continue;
                }
                /* recv 轮询超时时再查断链标志：置位就退出 recv 循环，
                 * 走下面的统一 teardown；否则继续服务本客户端。 */
                if (recv_err == ERR_TIMEOUT) {
                    if (s_tcp_link_down)
                        break;
                    continue;
                }
                /* 瞬时内存压力（风暴/洪泛下 pbuf 池耗尽）不应断开客户端；
                 * 但发送侧已判断链（s_tcp_link_down）时必须及时退出，不能
                 * 让持续 ERR_MEM 把已死的连接无限期留在 recv 循环里。 */
                if (recv_err == ERR_MEM) {
                    if (s_tcp_link_down)
                        break;
                    osDelay(2);
                    continue;
                }
                break;
            }
            g_tcps_last_exit = (int32_t)recv_err;
            g_tcps_exit_count++;

            /* teardown 持发送互斥量：先注销通道（ops 失效），再 close/delete，
             * 保证没有 tcp_send 正在使用将被释放的 conn；删完把 conn 置 NULL
             * 再放锁，后续发送在锁内看到 NULL 直接拒绝。 */
            if (osMutexAcquire(s_tcp_tx_mutex, osWaitForever) == osOK) {
                tcp_channel_deinit(&s_tcp_ch);
                /* close 前单独缩短发送超时：避免 FIN/残留数据刷出阻塞约 5s
                 * （预算定义见 TCP_SRV_CLOSE_TIMEOUT_MS 注释）。 */
                netconn_set_sendtimeout(newconn, TCP_SRV_CLOSE_TIMEOUT_MS);
                netconn_close(newconn);
                netconn_delete(newconn);
                s_tcp_ch.conn = NULL;
                osMutexRelease(s_tcp_tx_mutex);
            }
            /* 回 accept 下一客户端 */
        }

        netconn_delete(conn);
    }
}