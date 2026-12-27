# 对三轮 Review 的回应与价值评估

2026-12-28 ｜ 主 agent ｜ 当前 HEAD `22e909c`（b223）

## 一句话结论

三轮 review 的价值集中在 **「代码体检 + 可运行复核包」**：共落地 4 个可上机批次（b220/b221/b222/b223）与 3 套复核脚本，抓到过真缺陷（含 b221 自己引入的 P1 悬垂指针）。**没有一条 review 发现直接修好某个存档的画面问题**——存档 1 的 b215 突破（pass 内首次绑定纹理被推迟上传）和存档 2/3/4 的排查主线来自真机 hook 与 hy4f。

**建议继续，但换个用法**：每 2–3 天或每批高风险改动后做一次，明确给最新 commit 与改动范围，要求「审新 diff + 跑旧脚本验证修复结果」；画面归因不用 review 做。

## 总表

| 轮次（基线） | 已落地 | 对画面的直接帮助 | 误判 / 成本 |
|---|---|---|---|
| 第一轮 `NX2Maleoon-Review-20261227`（b202） | `WB` 开关语义+注释、swizzle 缓存签名冲突（`4fbe6e7`）；D-2 按 FS key 聚合校验（`5a41d7a`，后成为 passdbg agg 基础）；抓图/索引分离提醒；读档残影单追 320×180 模糊底图（→ R-03 线） | 间接：把调查带到高度瓦片链（0206），真根因由主 agent hook 找出 | 主假设「缺草=CPU 回写时序」不成立，第二轮自行撤回；命中率约一半 |
| 第二轮 `NX2Maleoon-Review2-d8df0be`（b215） | **最实在**：b220（`3ae7f2d`）视图有效尺寸 renderArea/passdump、过期断言、agg 严格化；b221（`235305d`）页追踪跨度、首用附件 layout init；b222（`a54bd28`）上传 5 态状态机等 | 无直接画面修复，但都是真正确性缺陷 | 蓝带→六槽 attctl 归因路径采纳，结论后被撤销（0215）；R-10 稳态计时建议未落地 |
| 第三轮 `NX2Maleoon-Review3-1e53d52`（b221，未含 b222） | b223（`22e909c`）：P1 指针悬垂修复（红绿验证）；passdbg 串 pass、失败回滚、切片严格视图、线性上传可读长度、f16 符号位、dump 超限日志、CLI 失败非零退出与槽后缀拉图 | 无 | 基线滞后，上传完成条件那批表已在 b222 解决，属重复 |

## 第一轮（Review 20261227，基线 b202 / f081035）

采纳并入库：

- `LARECOMP_MLN_WB` 语义与注释修正；两种采样通道映射共用 0x5433 缓存签名 → 改为独立签名（`4fbe6e7`）。
- D-2「按完整 FS key 全帧聚合比较」+ 输入完整性/截断校验 + 12 条离线单测（`5a41d7a`），后续一直作为 passdbg 对照工具。
- 方法提醒：MLN 抓 PNG 会等待 GPU、可能扰动回写时序 → 索引与抓图分开；读档残影单独追 320×180 模糊底图 → 形成 R-03/R-05 线程。

偏差：

- 「缺草先查高度数据在游戏读取前是否已写回（CPU 回写时序）」是错误方向。它促使做了高度瓦片数值对照（0206），但 b215 的真正修复点是 **pass 内首次绑定纹理被推迟到 pass 结束才上传 → 采样全零**（主 agent hook 发现，修复后存档 1 高度瓦片与 NVN 逐块一致、草/中景/山体恢复）。

## 第二轮（Review2 d8df0be，基线 b215）

采纳并入库：

- `3ae7f2d` b220：render target 按视图实际 mip 尺寸渲染（renderArea=各附件 level 尺寸最小值，而非 base 尺寸）、passdump 按 lv/ly/is3d 拷贝正确子资源、lower selftest 4 条过时断言、passdbg agg 严格模式（pass 编号从 0 连续、拒重复/短 key）与同帧 total 旁证。
- `235305d` b221：线性纹理页追踪跨度 `pitch > row` 时按 `(hb-1)*pitch+row`；新渲染附件首次使用补 `UNDEFINED→GENERAL` 布局转换（深度图从不走上传，原从未转换）。
- `a54bd28` b222：上传 5 态状态机 `NEVER/FULL/PARTIAL/TEMPORARY/UNSUPPORTED` + 重试上限 2 + `upl-partial miss` 日志 + 重开失败收尾；顺带修 passdump `R32_SFLOAT` 的 `esz`（16→4 B/px，1080p R32 不再被 32 MiB 上限静默跳过）；`test_mln_upl_state.py` 12 项。
- 确认保留 b215「先上传再采样」。
- 评价：三轮里命中率最高的一轮，`verify_d8.py` / `measure_rate.ps1` 一并可用。

未采纳 / 未结：

- 蓝带六槽 attctl/dfsk 逐槽屏蔽的排查路径被采用，但由此得出的 `edf53542` 归因在 0215 已撤销（F-056）。
- R-10「稳态每帧查纹理表/回写哈希/GPU 等待耗时」计时方案未落地，待画面修复后做。

## 第三轮（Review3 1e53d52，基线 b221）

采纳并入库（`22e909c` b223，全部离线单测通过）：

- **P1 回归**：`vk_begin_render` 把 `MlnVkTex *att_tex[i]` / `dtex` 跨 `vk_tex_get` 保存，`g_ntex==g_ctex` 时 realloc 使指针悬垂 → 改为 `index+1`、全部查完再按 `g_ntex` 解析。红绿验证：旧码报 `live C0 layout_ok got 0 want 1 / stale table untouched got 1 want 0 / no re-init on second pass got 3 want 2`，新码绿。
- passdbg 每 armed pass 清零 `g_pd_*` 与 C0 字段（原只清 `g_pd_natt`，中间空槽/纯深度 pass 会串上一 pass 的图）。
- `has_content` / `gpu_owned` 仅 `vk_begin_rendering` 成功后置位。
- `vk_tex_slice_view_ex`：颜色/深度/clear 用 strict，失败按未用/放弃处理；采样描述符绑定保留父视图回退；失败前 8 次打日志。
- 线性上传先核对 `storage_size` 可读长度（`span=(hb-1)*pitch+row`，`readable=min(span,storage_size)`），先清零 staging，`track_bytes=readable`。
- f16 预览补符号位；dump 超 32 MiB 记前 8 次日志。
- `passdbg_cli.py`：total 旁证只认恰一行且帧号匹配；发送/接收失败返回 1；`pull` 索引与同帧总数不一致返回 3；`pullpng` 支持 `p<id>_c<slot>.png`、指定 pass 缺图/不在索引返回 1。
- 6 条旧文档勘误已抄进任务书，旧条目逐条修订未完成（任务 #15）。

局限：

- 基线 `1e53d52` 不含 b222，其「上传完成条件」表针对的是已修代码（重复发现）。
- `verify_b221.py` 钉死源码摘要，改源码后直接失效（设计如此），需要 reviewer 随轮更新提取边界或改为只断言行为。

## 后续 review 的建议（如果继续）

1. **每次先给基线**：最新 HEAD sha + 本批改动文件/风险点 + 上轮问题清单，要求先回归上一轮脚本（最好由 reviewer 更新脚本使其在修复后仍能跑）。
2. **审什么**：资源生命周期与 realloc/指针失效、状态机失败回滚、Vulkan 用法（layout/同步/切片视图）、越界与可读长度、导出/CLI 失败路径、可运行的复现或单测。
3. **不审什么**：具体画面差异归因（哪个 shader/pass 导致缺雾、蓝带、残影、模糊遮罩）——hy4f 真机对照 + 主 agent hook 更准更快。
4. **节奏**：每 2–3 天，或每积累一批高风险改动后一轮；纯架构综述/长篇资料包可省。
5. **成本**：三轮 review 均为纯离线（零真机占用、零改仓库），消耗的是主 agent 离线修复与测试时间（b220–b223 共 4 批）；价值上与「画面推进」不成正比，与「重构期少埋雷」成正比。

## 引用

- `doc\NX2Maleoon-Review-20261227\`
- `doc\NX2Maleoon-Review2-d8df0be\`
- `doc\NX2Maleoon-Review3-1e53d52\`
- 提交：`4fbe6e7`、`5a41d7a`、`3ae7f2d`（b220）、`235305d`（b221）、`a54bd28`（b222）、`22e909c`（b223）