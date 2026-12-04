#ifndef ZCS_ZCS_H
#define ZCS_ZCS_H

/**
 * @file zcs.h
 * @brief 兼容聚合头：流媒体 API 由 libzms 提供，本头仅叠加 zcs_server 业务头。
 *
 * 新代码建议直接 include "zms/sdk.h" 与 "zms/sdk/streaming.h"。
 */
#include "zms/sdk.h"
#include "zms/sdk/streaming.h"
#include "zcs/egress/recorder/egress_zcs_recorder.h"
#include "zcs/egress/recorder/zcs_record_task.h"

#endif /* ZCS_ZCS_H */
