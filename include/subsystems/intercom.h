#ifndef SUBSYS_INTERCOM_H
#define SUBSYS_INTERCOM_H

#include <stdint.h>

/* V3.1.6 6.9 + A.9 (2026-12-08) 对讲 */

/* 0x87 事件状态 (6.9.6); 07/08 暂停/恢复停用 (设备内部处理) */
#define IC_ST_RECVED		0x01	/* 开始已接受, 准备中 */
#define IC_ST_ESTABLISHED	0x02	/* 建立成功 */
#define IC_ST_REJECT		0x03	/* 拒绝开始/建立失败/结束被拒绝 */
#define IC_ST_BROKEN		0x04	/* 运行中媒体/音频异常, 已退出 */
#define IC_ST_END		0x05	/* 正常结束/幂等确认已结束 */
#define IC_ST_TIMEOUT		0x06	/* 建立等待或会话超时, 已退出 */

/* Tag 4F 原因码 (6.9.7); 每条 87 必带 */
#define IC_RSN_NONE		0x00	/* 正常阶段 */
#define IC_RSN_BUSY		0x01	/* 其他会话占用 */
#define IC_RSN_INIT		0x02	/* 资源初始化/释放中 */
#define IC_RSN_MIC		0x03	/* 麦克风不可用 */
#define IC_RSN_SPK		0x04	/* 喇叭/输出不可用 */
#define IC_RSN_AUDIO_MOD	0x05	/* 音频模块异常 */
#define IC_RSN_UNSUP		0x06	/* 不支持对讲 */
#define IC_RSN_UNSUP_PARAM	0x07	/* 不支持本次接入/参数 */
#define IC_RSN_MEDIA_CONN	0x08	/* 媒体服务器连接失败 */
#define IC_RSN_EST_TIMEOUT	0x09	/* 建立超时 (30s) */
#define IC_RSN_LINK_LOST	0x0A	/* 运行中媒体链路中断 */
#define IC_RSN_TARGET_MISMATCH	0x0B	/* 结束目标与当前会话不匹配 */
#define IC_RSN_TIMEUP		0x0C	/* 600 秒上限 */
#define IC_RSN_EXPIRED		0x0D	/* 开始指令已过期 (Tag 55) */
#define IC_RSN_NO_TRUSTED_CLK	0x0E	/* 无法可信校验设备时间 */
#define IC_RSN_OTHER		0x7F	/* 其他 (必带 Tag 50 说明) */

/* 4E 查询当前状态 (6.9.4) */
#define IC_QS_IDLE		0x00	/* 空闲且具备开始条件 */
#define IC_QS_BUILDING		0x01	/* 已接受, 正在建立 */
#define IC_QS_TALKING		0x02	/* 对讲中 */
#define IC_QS_RELEASING		0x03	/* 正在结束/释放 */
#define IC_QS_UNAVAILABLE	0x04	/* 不可用 */

/* 0x06 操作 */
#define IC_OP_START		0x01
#define IC_OP_STOP		0x02

/* Tag (6.9.3) */
#define IC_TAG_CUR_SESSION	0x1B	/* 当前占用会话 (查询/忙拒绝) */
#define IC_TAG_STATE		0x4E
#define IC_TAG_REASON		0x4F
#define IC_TAG_DESC		0x50
#define IC_TAG_MEDIA_MODE	0x51	/* 01 RTSP (A.9 首版) */
#define IC_TAG_PUSH_URL		0x52	/* 主板上行发布 (ANNOUNCE) */
#define IC_TAG_PULL_URL		0x53	/* 主板下行拉取 (PLAY) */
#define IC_TAG_EXPIRE		0x55	/* 开始失效时间 Unix ms */

/* 06 开始 (V3.1.6+A.9): TLV 51/52/53/55 必带, 54 忽略 */
void intercom_handle_start(uint64_t seq, uint32_t session_id,
			   const char *push_url, const char *pull_url,
			   uint64_t expire_ms);

/* 06 开始参数不完整: 87/03+结果01+4F=7F (6.9.7 参数错误路径) */
void intercom_handle_start_bad(uint64_t seq, uint32_t session_id);

/* 06 结束: 去重/0B/幂等规则 (6.9.9) */
void intercom_handle_stop(uint64_t seq, uint32_t session_id);

/* 0x02/功能码 0x09/操作码 0x01 查询: 4E + 1B + 4F (6.9.4) */
void intercom_handle_query(uint64_t seq);

/* MQTT 掉线: 静默收尾+自动恢复播报 (6.9.9 #7) */
void intercom_on_mqtt_offline(void);

uint8_t intercom_active(void);

#endif /* SUBSYS_INTERCOM_H */
