package com.aliothmoon.maafw;

/**
 * 特权进程回投执行事件；app 侧 MaaFrameworkRunnerPort 转成 RunnerEvent / RunnerState
 * 全部 oneway：native 回调线程不能被 app 侧阻塞
 */
oneway interface IMaaRunnerCallback {

    /** MaaFramework 的原始通知（MaaMsg.h 的 message + details_json） */
    void onEvent(String message, String detailsJson) = 1;

    void onTaskStarted(String taskName, int index, int total) = 2;

    /**
     * cancelled：没成功是因为外壳叫停了这一轮，不是任务自己失败
     * 放在末尾：新旧两端对不上时缺的那个读成 false，照旧按失败收
     */
    void onTaskFinished(String taskName, boolean success, String message, boolean cancelled) = 3;

    /** outcome 取 RunOutcome 的取值；reason 仅在整轮失败时非空，AGENT_LAUNCH_FAILED 时是失败 agent 的序号 */
    void onFinished(int outcome, String reason) = 4;

    void onAgentOutput(String line, boolean fromStderr) = 5;

    /** 一个 agent child 已 connect（含本轮复用已在线的）；[exec] 是真正拉起的可执行体，不是 PI 的 child_exec */
    void onAgentConnected(int index, int total, String exec) = 6;

    /**
     * 一个 agent child 没被要求退出却退了；exitCode 被信号杀死时为 128 + 信号号，
     * crashReport 是 log/crash/ 下的现场文件名，没捞到为 null
     */
    void onAgentExited(int index, String exec, int exitCode, String crashReport) = 7;

    /**
     * 派发端完成业务终态/依赖判定后的结构化单任务结果（TaskOutcomeWire JSON）；
     * 与 onTaskFinished 兼容共存，executionId 用于 App 侧严格隔离旧轮迟到回调。
     */
    void onTaskOutcomeJson(String executionId, String outcomeJson) = 8;

    /**
     * 整轮执行收口时的权威结果摘要（RunSummaryWire JSON），包含首因 errorCode/causeEventId、
     * stopOrigin 与完整逐任务结果；与 onFinished 兼容共存，防止 oneway 丢失或迟到覆盖。
     */
    void onRunSummaryJson(String executionId, String summaryJson) = 9;
}
