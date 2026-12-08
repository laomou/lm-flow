//! Node claiming, dispatch, execution, and ordered output flushing.

use super::*;

/// RAII token shared by delegated `Process` and `Close` callbacks. The graph-wide
/// atomic is what makes a DelegatingExecutor genuinely serial even when several
/// host threads enter blocking APIs or call `pump_step` concurrently.
pub(super) struct DelegatedRunningGuard<'a>(&'a AtomicBool);

impl Drop for DelegatedRunningGuard<'_> {
    fn drop(&mut self) {
        self.0.store(false, Ordering::Release);
    }
}

impl GraphInner {
    pub(super) fn state(&self) -> State {
        *self.state.lock().expect("state lock poisoned")
    }
    pub(super) fn set_state(&self, s: State) {
        *self.state.lock().expect("state lock poisoned") = s;
        if s == State::Terminated {
            self.request_wakeup();
        }
    }

    pub(super) fn send(&self, edge: EdgeId, mut pkt: Packet, blocking: bool) -> Result<()> {
        match self.state() {
            State::Running => {}
            State::Draining | State::Terminated => return Err(Error::Closed),
            s => {
                return Err(Error::State(format!(
                    "send requires the graph to be Running (current {s:?}); call start first"
                )))
            }
        }
        if self.shared.is_cancelled() {
            return Err(Error::Cancelled);
        }
        if let Some(e) = self.shared.first_error() {
            return Err(e);
        }
        if self.edges[edge].is_closed() {
            return Err(Error::Closed);
        }
        // Stream data cannot carry internal lifecycle/bound sentinels.
        if !pkt.timestamp().is_allowed_in_stream() {
            return Err(Error::InvalidArg(
                format!("packets on a graph input port must carry an explicit timestamp in the legal stream range (UNSET and other internal sentinels are invalid): {}", pkt.timestamp()),
            ));
        }

        // Reject callback reentry before pumping delegated work for backpressure.
        if self.edges[edge].is_ingress_owner() {
            return Err(Error::State(
                "cannot send to the same input from its dispatch callback".into(),
            ));
        }
        // 全局水位:超限时把压力转化成图输入口背压(§7.5)。
        let mut watermark_blocked = false;
        while self.shared.over_watermark() {
            if !blocking {
                return Err(Error::WouldBlock);
            }
            if !watermark_blocked {
                watermark_blocked = true;
                self.begin_watermark_block(edge);
            }
            // 长时间背压等待期间图可能被取消/出错,及时退出而不是傻等。
            if self.shared.is_cancelled() {
                self.finish_watermark_block(edge, false);
                return Err(Error::Cancelled);
            }
            if let Some(e) = self.shared.first_error() {
                self.finish_watermark_block(edge, false);
                return Err(e);
            }
            // 先记活动代数,再尝试推进/等待 —— 避免判定与等待之间丢唤醒。
            let before = self.activity_gen();
            if self.pump_step() {
                continue; // 在调用线程上推进了主线程执行器
            }
            // 本线程推不动。若线程池还有在飞任务,就等它们排水(这才是真正的背压);
            // 若全图都空了水位却下不去(如下游无人消费),那是真卡死 —— 报错而非永久阻塞。
            if self.workers_idle() {
                self.finish_watermark_block(edge, false);
                return Err(Error::WouldBlock);
            }
            self.wait_activity_since(before, std::time::Duration::from_millis(100));
        }
        if watermark_blocked {
            self.finish_watermark_block(edge, true);
        }

        // Do not reserve this input while pumping/waiting for watermark space:
        // delegated callbacks may need to close or send on it. Serialize only commit.
        let mut ingress = self.edges[edge].enter_ingress(blocking)?;
        let result = (|| {
            if self.edges[edge].is_closed() {
                return Err(Error::Closed);
            }
            if self.shared.is_cancelled() {
                return Err(Error::Cancelled);
            }
            if let Some(error) = self.shared.first_error() {
                return Err(error);
            }
            // 时间戳单调性:图输入口强制校验(ADR #23)
            self.check_input_monotonic(edge, &pkt)?;
            if self.full_stats() {
                pkt.rebase_ingress_us(self.epoch_us());
            }

            // 分发给该边的所有消费者(各自一份引用)与 poller/observer
            self.dispatch(edge, std::slice::from_ref(&pkt)); // 单包不必为它分配 Vec
            self.schedule_consumers(edge);
            Ok(())
        })();
        if ingress.release_unless_closing() {
            self.close_edge_committed(edge);
            self.set_state_draining_if_all_inputs_closed();
        }
        result
    }

    /// 图输入口的时间戳必须严格递增(ADR #23)。
    ///
    /// 参照值单独记录在边上,而不是看队列里剩什么 —— 否则队列一排空,
    /// 回退甚至重复的时间戳就能悄悄混进来,下游行为随之变得难以解释。
    pub(super) fn check_input_monotonic(&self, edge: EdgeId, pkt: &Packet) -> Result<()> {
        let e = &self.edges[edge];
        let mut last = e.last_sent.lock().expect("timestamp lock poisoned");
        if *last != Timestamp::unset() && pkt.timestamp() <= *last {
            return Err(Error::InvalidArg(format!(
                "graph input port `{}` timestamps must be strictly increasing: previous {}, this one {}",
                e.name,
                *last,
                pkt.timestamp()
            )));
        }
        *last = pkt.timestamp();
        Ok(())
    }

    /// Debug-only check for internal output data. Graph inputs are checked in
    /// every build; ADR #23 deliberately keeps this hot-path check out of release
    /// builds. A single flush may contain equal timestamps (for example route-all
    /// fanout), but never a regression. Bounds use the same history, so data can
    /// equal a published bound but can never travel behind it; dispatch publishes
    /// the next implicit bound after each non-empty flush, which also rejects
    /// duplicate timestamps across flushes.
    #[cfg(debug_assertions)]
    pub(super) fn check_output_monotonic(
        edge: &Edge,
        packets: &[Packet],
    ) -> std::result::Result<(), String> {
        if packets.is_empty() {
            return Ok(());
        }
        // Keep the nested lock order consistent with advance_published_bound:
        // last_published_bound is always acquired before last_sent.
        let published = *edge
            .last_published_bound
            .lock()
            .expect("published-bound lock poisoned");
        let mut last = edge.last_sent.lock().expect("timestamp lock poisoned");
        let mut previous = *last;
        for packet in packets {
            let timestamp = packet.timestamp();
            if timestamp < published {
                return Err(format!(
                    "internal edge `{}` emitted timestamp {} behind published bound {}",
                    edge.name, timestamp, published
                ));
            }
            if previous != Timestamp::unset() && timestamp < previous {
                return Err(format!(
                    "internal edge `{}` timestamps must be monotonic: previous {}, this one {}",
                    edge.name, previous, timestamp
                ));
            }
            previous = timestamp;
        }
        *last = previous;
        Ok(())
    }

    /// Advance the published-bound history. Lower or duplicate bounds retain the
    /// existing ignore behavior. Debug builds additionally reject an advancing
    /// bound that contradicts data already emitted on the same edge.
    fn advance_published_bound(edge: &Edge, bound: Timestamp) -> std::result::Result<bool, String> {
        let mut last = edge
            .last_published_bound
            .lock()
            .expect("published-bound lock poisoned");
        if bound <= *last {
            return Ok(false);
        }
        #[cfg(debug_assertions)]
        {
            let last_sent = *edge.last_sent.lock().expect("timestamp lock poisoned");
            if bound < last_sent {
                return Err(format!(
                    "internal edge `{}` published bound {} precedes last data timestamp {}",
                    edge.name, bound, last_sent
                ));
            }
        }
        *last = bound;
        Ok(true)
    }

    /// Invoke one observer without letting a safe-Rust callback unwind through
    /// scheduler internals. A panic is a fatal graph error, but dispatch must
    /// still return normally so reservations and invocation slots are released.
    fn invoke_observer(&self, edge_id: EdgeId, observer: &Observer, packet: &Packet) -> bool {
        match observer {
            Observer::C { cb, user, .. } => {
                let ffi = crate::ffi::borrow_packet(packet);
                unsafe { cb(*user, ffi) };
                true
            }
            Observer::Rust { callback, .. } => {
                match catch_unwind(AssertUnwindSafe(|| callback(packet))) {
                    Ok(()) => true,
                    Err(payload) => {
                        let message = payload
                            .downcast_ref::<&str>()
                            .map(|s| (*s).to_owned())
                            .or_else(|| payload.downcast_ref::<String>().cloned())
                            .unwrap_or_else(|| "non-string panic payload".to_owned());
                        self.shared.record_error(Error::Kernel(format!(
                            "Rust observer panicked on edge `{}`: {message}",
                            self.edges[edge_id].name
                        )));
                        self.notify_activity();
                        self.request_wakeup();
                        false
                    }
                }
            }
        }
    }

    /// 把一批包投递到边的消费者与订阅者。
    /// 把一批包投递到边的每个消费者队列。**只读 `packets`**(逐个 `clone` 引用计数),
    /// 故取切片而非 `Vec` —— 让调用方保留缓冲的所有权与容量。
    pub(super) fn dispatch(&self, edge_id: EdgeId, packets: &[Packet]) {
        let edge = &self.edges[edge_id];
        if edge.is_graph_output && self.full_stats() {
            for pkt in packets {
                self.record_e2e(pkt);
            }
        }

        // 订阅者(poller / observer)各自独立一份
        {
            let pollers = edge
                .pollers
                .lock()
                .expect("poller list lock poisoned")
                .clone();
            let mut any = false;
            for p in &pollers {
                for pkt in packets {
                    any |= p.push(self, pkt.clone());
                }
            }
            if any {
                self.notify_activity();
            }
        }
        {
            // 快照订阅者后**释放锁再回调** —— 回调是宿主代码(可能慢、可能回调进引擎),
            // 持锁调用会造成争用甚至重入死锁(observer 若又触达同一条边的 observers 锁)。
            // observer 只增不删,快照是安全的。
            let observers: Vec<Observer> = {
                let guard = edge.observers.lock().expect("observer list lock poisoned");
                if guard.is_empty() {
                    Vec::new()
                } else {
                    guard.clone()
                }
            };
            'dispatch: for observer in &observers {
                for pkt in packets {
                    if !self.invoke_observer(edge_id, observer, pkt) {
                        break 'dispatch;
                    }
                }
            }
        }

        // 内部消费者:每个输入口一份(仅克隆引用计数)
        for &(node, port) in &edge.consumers {
            let cap = if self.nodes[node].input_is_back_edge[port] {
                Some(1) // 反馈寄存器:cap-1 drop-old,只留最新一包
            } else {
                match &self.nodes[node].policy {
                    InputPolicy::FixedSize { capacity } => Some(*capacity),
                    _ => None,
                }
            };
            let mut dropped = 0u64;
            let mut evicted = Vec::new();
            // fixed_size and feedback registers destructively evict the queue
            // prefix. Serialize that mutation with try_claim's readiness+pop
            // critical section; the lock order is always consumer sched -> queue.
            let sched = cap.map(|_| {
                self.nodes[node]
                    .sched
                    .lock()
                    .expect("scheduler lock poisoned")
            });
            let mut q = self.nodes[node].input_queues[port]
                .lock()
                .expect("queue lock poisoned");
            // An accepted send or producer flush may still be dispatching when
            // cancellation/error closes a consumer. Check under the queue lock
            // so it cannot refill an input after forced-close cleanup drains it.
            if self.shared.is_cancelled() || self.shared.has_error() {
                continue;
            }
            for pkt in packets {
                // fixed_size:满则丢最旧的。这是**有意的有损**策略,且不阻塞上游,
                // 故与「内部边不背压」不冲突,而是其配套的内存约束手段。
                if let Some(cap) = cap {
                    while q.len() >= cap {
                        if let Some(old) = q.pop_front() {
                            self.nodes[node].input_queue_bytes[port]
                                .fetch_sub(old.byte_size(), Ordering::SeqCst);
                            self.shared.on_dequeue(old.byte_size());
                            evicted.push(old);
                            dropped += 1;
                        } else {
                            break;
                        }
                    }
                }
                self.shared.on_enqueue(pkt.byte_size());
                self.nodes[node].input_queue_bytes[port]
                    .fetch_add(pkt.byte_size(), Ordering::SeqCst);
                q.push_back(pkt.clone());
            }
            let depth = q.len();
            let queued_bytes = self.nodes[node].input_queue_bytes[port].load(Ordering::SeqCst);
            self.nodes[node].input_queue_stats[port]
                .peak_packets
                .fetch_max(depth, Ordering::Relaxed);
            self.nodes[node].input_queue_stats[port]
                .peak_bytes
                .fetch_max(queued_bytes, Ordering::Relaxed);
            // 高水位:depth 本就为软限告警算好了,这里顺手 fetch_max —— 定位积压节点。
            if self.basic_stats() {
                self.nodes[node]
                    .stats
                    .peak_queue_depth
                    .fetch_max(depth, Ordering::Relaxed);
            }
            drop(q);
            drop(sched);
            // Dropping a foreign payload may reenter host code; do it only after
            // releasing both the input queue and consumer scheduler locks.
            drop(evicted);
            // 入队后,该口不会再来 <= 最后这个包时间戳的数据
            if let Some(last) = packets.last() {
                self.nodes[node].advance_bound(port, last.timestamp().next_allowed_in_stream());
            }
            if dropped > 0 {
                self.note_dropped(edge_id, dropped);
            }
            self.warn_if_over_soft_limit(edge_id, depth);
        }
        if let Some(last) = packets.last() {
            self.publish_bound(edge_id, last.timestamp().next_allowed_in_stream());
        }
    }

    /// 记录丢包。**绝不静默**:首次丢弃打 WARN,之后按指数退避,避免日志洪水。
    pub(super) fn note_dropped(&self, edge_id: EdgeId, n: u64) {
        let e = &self.edges[edge_id];
        let before = e.dropped.fetch_add(n, Ordering::Relaxed); // 纯计数器
        let after = before + n;
        if before == 0 || after.is_power_of_two() {
            runtime::log_warn(&format!(
                "edge `{}` has dropped {} packets total due to the fixed_size policy (consumer can't keep up; observe with dropped_count)",
                e.name, after
            ));
        }
    }

    /// 内部边只有软水位:超了告警,但**不阻塞生产者**(§7.5)。
    pub(super) fn warn_if_over_soft_limit(&self, edge_id: EdgeId, depth: usize) {
        let limit = self.shared.config.max_queue_size;
        if limit == 0 || depth <= limit {
            return;
        }
        // 指数退避,避免日志洪水:depth 恰为 limit 的 2^k 倍时才打
        let ratio = depth / limit;
        if ratio.is_power_of_two() {
            runtime::log_warn(&format!(
                "edge `{}` has {} packets backlogged (soft limit {}); consumer may not be keeping up",
                self.edges[edge_id].name, depth, limit
            ));
        }
    }

    pub(super) fn schedule_consumers(&self, edge: EdgeId) {
        let consumers: Vec<NodeId> = self.edges[edge].consumers.iter().map(|&(n, _)| n).collect();
        for n in consumers {
            self.schedule_node(n);
        }
    }

    /// 把一个已认领的调用派给节点所属的执行器。
    /// 与 `try_claim` 1:1 配对(每次成功认领派一个任务)。
    ///
    /// 全局 `in_flight` 已在认领仍持节点调度锁时递增,这里不能再加。否则
    /// `try_claim` 返回到任务真正入队之间会出现「节点已有已认领调用、全局仍显示空闲」
    /// 的窗口,`wait_done` 可能把正常排空误报成卡死。
    pub(super) fn dispatch_task(&self, n: NodeId) {
        let executor = &self.executors[self.nodes[n].executor];
        if !executor.submit(n) {
            // 池已关停(仅发生在拆图时):撤销全局计数。该次认领残留在 ready 里,
            // 但拆图路径不依赖精确排空(GraphInner::drop 兜底关流),不会死锁。
            self.in_flight.fetch_sub(1, Ordering::SeqCst);
        } else if executor.is_delegating() {
            self.request_wakeup();
        }
        self.notify_activity();
    }

    /// 线程池工作线程的入口。
    pub fn run_node_on_worker(&self, n: NodeId) {
        self.run_node(n);
        self.in_flight.fetch_sub(1, Ordering::SeqCst);
        if self.shared.is_cancelled() || self.shared.has_error() {
            self.resume_blocked_flushes();
            self.finish_all_backpressure_blocks();
        }
        self.notify_activity();
    }

    /// 线程池延迟任务入口：只有当前代次的等待 Source 会被重新放行。
    pub fn wake_source_on_worker(&self, n: NodeId, generation: u64) {
        let node = &self.nodes[n];
        if node.source_wake_generation.load(Ordering::SeqCst) != generation {
            self.notify_activity();
            return;
        }
        node.source_waiting.store(false, Ordering::SeqCst);
        node.source_wait_reason.store(0, Ordering::Relaxed);
        node.source_wake_deadline_us.store(0, Ordering::Relaxed);
        if matches!(self.state(), State::Running | State::Draining)
            && !self.shared.is_cancelled()
            && !self.shared.has_error()
            && !node.source_done.load(Ordering::SeqCst)
        {
            self.schedule_node(n);
        } else {
            let _ = self.maybe_close(n);
        }
        self.notify_activity();
    }

    pub fn executor_task_completed(&self) {
        self.notify_activity();
        self.request_wakeup();
    }

    /// 执行器空闲 = 没有已认领调用,且没有委托给宿主线程的待办。
    ///
    /// `in_flight` 在 `try_claim` 内、仍持节点调度锁时递增,覆盖「已认领但尚未入队」
    /// 的阶段;否则并发关流可能撞上瞬时假空闲。
    pub(super) fn workers_idle(&self) -> bool {
        self.in_flight.load(Ordering::SeqCst) == 0
            && !self.delegated_running.load(Ordering::Acquire)
            && self
                .executors
                .iter()
                .all(|executor| !executor.has_pending_work())
    }

    /// 逻辑空闲还要求没有因内部容量不足而保留的待刷新 staging。
    pub(super) fn is_idle(&self) -> bool {
        self.workers_idle()
            && self
                .blocked_flush_nodes
                .lock()
                .expect("blocked flush lock poisoned")
                .is_empty()
    }

    /// 任何进展都要通知:取到输出、节点关闭、出错、任务入队/完成。
    /// 否则阻塞中的宿主线程会白等到超时。
    pub(super) fn notify_activity(&self) {
        let (m, cv) = &self.activity;
        let mut a = m.lock().unwrap_or_else(|e| e.into_inner());
        a.gen = a.gen.wrapping_add(1);
        // 代数**必须**递增(防丢唤醒的本体);但没人在等时就别去做那次 futex 唤醒。
        let wake = a.waiters > 0;
        drop(a);
        if wake {
            cv.notify_all();
        }
    }

    /// 读取当前活动代数。**必须在判断 is_idle/is_done 之前读取**,再据此 `wait_activity_since`,
    /// 否则会丢唤醒:若在「判断非空闲」与「开始等待」之间任务恰好全部完成,
    /// 等待会一直睡到超时(那 55ms 的假慢就是这么来的)。
    pub(super) fn activity_gen(&self) -> u64 {
        self.activity
            .0
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .gen
    }

    /// 等到活动代数不等于 `before`(即有新进展)或超时。
    pub(super) fn wait_activity_since(&self, before: u64, timeout: std::time::Duration) {
        let (m, cv) = &self.activity;
        let mut a = m.lock().unwrap_or_else(|e| e.into_inner());
        if a.gen != before {
            return; // 已有进展,不必等(也就不必登记为等待者)
        }
        // 在**持锁**期间登记:notifier 要么看见它(会 wake),要么还没拿到锁
        // (那它递增的 gen 会让下面的谓词立刻为假)。见 `Activity` 的说明。
        a.waiters += 1;
        let (mut guard, _res) = cv
            .wait_timeout_while(a, timeout, |x| x.gen == before)
            .unwrap_or_else(|e| e.into_inner());
        guard.waiters -= 1;
        drop(guard);
    }

    /// 认领一次调用:在锁下**原子地**取一个 context 槽、按对齐时间戳弹入输入、分配序号,
    /// 放进 `ready` 待执行。成功返回 true —— 调用方应随即 `dispatch_task` 派一个任务。
    ///
    /// readiness 与弹包必须在同一把锁下完成,否则两个并发认领会取到同一时间戳的包。
    pub(super) fn try_claim(&self, n: NodeId) -> bool {
        if self.shared.has_error()
            || self.shared.is_cancelled()
            || self.paused.load(Ordering::SeqCst)
        {
            return false;
        }
        let node = &self.nodes[n];
        let mut s = node.sched.lock().expect("scheduler lock poisoned");
        if !s.opened || s.close_started {
            return false;
        }
        if s.blocked_flush.is_some() {
            return false; // 先把已完成调用的 staging 刷出去,再认领新输入
        }
        if s.in_flight >= node.max_in_flight {
            return false; // 达容量上限;释放槽后由 finish→schedule_node 重扫
        }
        // 就绪判定(会短暂锁 input_queues / input_bounds,锁序 sched→queue/bound 一致)
        let Some(ready) = node.readiness() else {
            return false;
        };
        let ts = ready.ts;
        let slot = s
            .free_slots
            .pop()
            .expect("a free slot must exist when in_flight < max");
        let seq = s.next_seq;
        s.next_seq += 1;
        s.in_flight += 1;
        s.ready.push_back((slot, seq));
        self.in_flight.fetch_add(1, Ordering::SeqCst);

        // 仍持 sched 锁弹入输入 —— 保证 readiness+pop 原子。该槽此刻独占(刚从 free 取出)。
        let ctx = unsafe { node.ctx_slot(slot) };
        ctx.reset();
        // 批处理:按就绪期算好的计划,给每个正向口整批弹包。各口取数可以不同
        // (对齐语义,见 `batch_readiness`)。input_ts = 本批末尾的对齐时间戳,下游单调。
        if let Some(plan) = &ready.batch {
            for &(port, count) in &plan.take {
                let remaining = {
                    let mut q = node.input_queues[port].lock().expect("queue lock poisoned");
                    for _ in 0..count {
                        let Some(p) = q.pop_front() else { break };
                        node.input_queue_bytes[port].fetch_sub(p.byte_size(), Ordering::SeqCst);
                        self.shared.on_dequeue(p.byte_size());
                        if self.basic_stats() {
                            node.stats.packets_in.fetch_add(1, Ordering::Relaxed);
                        }
                        ctx.input_batches[port].push(p);
                    }
                    q.len() // 顺手读,省一次同一把锁的再获取(ADR #36)
                };
                // 每个参与口都推进到末尾时间戳之后 —— 与 sync 一致:即便某口本批一个包
                // 都没取到,也要告诉下游「本口不会再有 <= last_ts 的数据」。对齐保证了
                // 各口 <= last_ts 的包都已被消费(每轮取的是全局最小)。
                node.advance_bound(port, plan.last_ts.next_allowed_in_stream());
                ctx.inputs_done[port] =
                    node.input_closed[port].load(Ordering::SeqCst) && remaining == 0;
            }
            // 反馈口:多输入口的 batch 才使 batch + back_edges 成为可能(单口时它凑不出
            // 「至少一个正向口 + 一个反馈口」)。语义与其它策略一致 —— 每次触发读一次最新值,
            // 不参与对齐、不推进 bound。
            for port in 0..node.input_queues.len() {
                if !node.input_is_back_edge[port] {
                    continue;
                }
                let (popped, remaining) = {
                    let mut q = node.input_queues[port].lock().expect("queue lock poisoned");
                    let p = q.pop_front();
                    (p, q.len())
                };
                if let Some(p) = popped {
                    node.input_queue_bytes[port].fetch_sub(p.byte_size(), Ordering::SeqCst);
                    self.shared.on_dequeue(p.byte_size());
                    if self.basic_stats() {
                        node.stats.packets_in.fetch_add(1, Ordering::Relaxed);
                    }
                    ctx.inputs[port] = Some(p);
                }
                ctx.inputs_done[port] =
                    node.input_closed[port].load(Ordering::SeqCst) && remaining == 0;
            }
            ctx.input_ts = plan.last_ts;
            return true;
        }
        for port in 0..node.input_queues.len() {
            if node.input_is_back_edge[port] {
                // 反馈寄存器:取最新一包(队列 cap-1),不参与 ts 对齐、不推进 bound。
                // 首拍(尚无反馈)队列为空 → ctx.inputs[port] = None,内核看到空反馈,自处理。
                let (popped, remaining) = {
                    let mut q = node.input_queues[port].lock().expect("queue lock poisoned");
                    let p = q.pop_front();
                    (p, q.len())
                };
                if let Some(p) = popped {
                    node.input_queue_bytes[port].fetch_sub(p.byte_size(), Ordering::SeqCst);
                    self.shared.on_dequeue(p.byte_size());
                    if self.basic_stats() {
                        node.stats.packets_in.fetch_add(1, Ordering::Relaxed);
                    }
                    ctx.inputs[port] = Some(p);
                }
                ctx.inputs_done[port] =
                    node.input_closed[port].load(Ordering::SeqCst) && remaining == 0;
                continue;
            }
            // 只处理「参与本次触发」的口(SyncSet:就绪组;其余策略:全部口)。
            // 非参与口原样不动:不弹包、不推进 bound —— 它的包(可能属别的组)留给下次。
            let participates = ready.ports.as_ref().is_none_or(|set| set.contains(&port));
            if !participates {
                continue;
            }
            // 只取时间戳恰好等于 ts 的包;某口在该时刻没有数据是合法的(算子看到空包),
            // 这正是时间戳对齐的语义 —— 若无条件每口弹一个,就会把不同时刻的数据配到一起。
            // 一次临界区办三件事:读队首 ts、按需弹包、读剩余长度。
            // 原先 `front_ts` / `pop_front` / `queue_len` 各拿一次**同一把**队列锁(每口 3 次)。
            // 安全性:全程持 `sched`。fixed_size/反馈队列的 destructive dispatch 也先持
            // consumer `sched` 再锁 queue,与 readiness+pop 互斥;其余线程只 push 尾部。
            // 只取时间戳恰好等于 ts 的包;某口在该时刻没有数据是合法的(算子看到空包),
            // 这正是时间戳对齐的语义 —— 若无条件每口弹一个,就会把不同时刻的数据配到一起。
            let (popped, remaining) = {
                let mut q = node.input_queues[port].lock().expect("queue lock poisoned");
                let hit = q.front().map(|p| p.timestamp()) == Some(ts);
                let p = if hit { q.pop_front() } else { None };
                (p, q.len())
            };
            if let Some(p) = popped {
                node.input_queue_bytes[port].fetch_sub(p.byte_size(), Ordering::SeqCst);
                self.shared.on_dequeue(p.byte_size());
                if self.basic_stats() {
                    node.stats.packets_in.fetch_add(1, Ordering::Relaxed);
                }
                ctx.inputs[port] = Some(p);
            }
            node.advance_bound(port, ts.next_allowed_in_stream());
            // `remaining` 与 pop 同一临界区内读得。这不改语义:`inputs_done` 还要求
            // `input_closed`,而关流后不再有 push,长度已稳定。
            ctx.inputs_done[port] =
                node.input_closed[port].load(Ordering::SeqCst) && remaining == 0;
        }
        // 源节点无输入包,用认领序号当单调时间戳(auto-emit 继承 → 下游单调,复用 seq 重排)。
        ctx.input_ts = if node.is_source() {
            Timestamp(seq as i64)
        } else {
            ts
        };
        true
    }

    /// 尽力填满容量:反复认领并派任务,直到无法再认领。
    /// `max_in_flight == 1` 时每轮至多派一个,与串行行为一致。
    pub(super) fn schedule_node(&self, n: NodeId) {
        while self.try_claim(n) {
            self.dispatch_task(n);
            // 本次认领已从某些内部输入队列弹包,可能为上游腾出了容量。
            self.resume_blocked_flushes();
        }
    }

    /// Try to enter the graph-wide delegated callback section. The same token is
    /// used for `Process` and `Close`, so either callback excludes the other even
    /// when host threads race through `pump_step` or a blocking wait.
    pub(super) fn try_acquire_delegated_running(&self) -> Option<DelegatedRunningGuard<'_>> {
        self.delegated_running
            .compare_exchange(false, true, Ordering::Acquire, Ordering::Relaxed)
            .ok()
            .map(|_| DelegatedRunningGuard(&self.delegated_running))
    }

    /// 跑一个委托给宿主线程的任务。返回是否真的跑了。
    ///
    /// 多个宿主线程可能同时进入阻塞接口；原子闸门保证同一张图一次只由一个线程
    /// 执行委托任务。游标则让多个委托执行器轮询取任务，避免固定从第一个开始导致饥饿。
    pub(super) fn run_one_main_task(&self) -> bool {
        let Some(_running) = self.try_acquire_delegated_running() else {
            return false;
        };

        let len = self.executors.len();
        let start = self.delegated_cursor.fetch_add(1, Ordering::Relaxed) % len;
        let next = (0..len).find_map(|offset| {
            let index = (start + offset) % len;
            self.executors[index]
                .take_delegated()
                .map(|node| (index, node))
        });
        match next {
            Some((index, n)) => {
                self.delegated_cursor
                    .store(index.wrapping_add(1), Ordering::Relaxed);
                let started = self.full_stats().then(Instant::now);
                self.run_node(n);
                self.in_flight.fetch_sub(1, Ordering::SeqCst);
                self.executors[index].complete_delegated(started.map(|started| started.elapsed()));
                self.notify_activity();
                true
            }
            None => false,
        }
    }

    /// 执行一步:跑一个委托宿主回调(Process),或推进一次关流(至多一个 Close 尝试)。
    /// 返回是否真的做了事。
    pub(super) fn pump_step(&self) -> bool {
        // A finished branch must not wait for an unrelated delegated queue to
        // drain. Close candidates are recorded lazily, so the common no-Close
        // path keeps its O(1) dispatch behavior.
        if self.close_ready_count.load(Ordering::Acquire) != 0 {
            if self.try_advance_closing() {
                return true;
            }
            return self.run_one_main_task();
        }
        self.run_one_main_task() || self.try_advance_closing()
    }

    pub(super) fn delegated_tasks_pending(&self) -> bool {
        self.executors
            .iter()
            .any(|executor| executor.is_delegating() && executor.pending() > 0)
    }

    pub(super) fn request_wakeup(&self) {
        self.wakeup_generation.fetch_add(1, Ordering::AcqRel);
        if self
            .wakeup_pending
            .compare_exchange(false, true, Ordering::AcqRel, Ordering::Acquire)
            .is_err()
        {
            return;
        }
        let callback = self
            .wakeup_callback
            .lock()
            .unwrap_or_else(|error| error.into_inner());
        let Some(callback) = callback.as_ref() else {
            self.wakeup_pending.store(false, Ordering::Release);
            return;
        };
        // 持锁调用是刻意的：clear_wakeup_callback 必须等已进入的回调返回，C/Python
        // 宿主随后才能安全释放 user 指针。回调契约禁止重入 graph API，只允许投递事件。
        if catch_unwind(AssertUnwindSafe(|| callback())).is_err() {
            self.wakeup_pending.store(false, Ordering::Release);
            runtime::log_warn("graph wakeup callback panicked; wakeup re-armed");
        }
    }

    pub(super) fn set_wakeup_callback(&self, callback: Option<WakeupCallback>) {
        *self
            .wakeup_callback
            .lock()
            .unwrap_or_else(|error| error.into_inner()) = callback;
        self.wakeup_pending.store(false, Ordering::Release);
        if self.delegated_tasks_pending()
            || self.shared.is_cancelled()
            || self.shared.has_error()
            || self.state() == State::Terminated
        {
            self.request_wakeup();
        }
    }

    pub(super) fn run_node(&self, n: NodeId) {
        let node = &self.nodes[n];
        // 取出一个待执行的调用(认领时已把输入弹进对应槽)。
        let inv = {
            node.sched
                .lock()
                .expect("scheduler lock poisoned")
                .ready
                .pop_front()
        };
        let Some((slot, seq)) = inv else {
            // 认领与派任务 1:1,理论上不会为空;稳妥起见走一遍收尾。
            self.finish(n);
            return;
        };

        // A claim may have waited in the executor queue while the graph stopped.
        // Retire it through the normal ordered-completion path without entering
        // user code, so slots, input references, and in-flight counts are released.
        if self.shared.is_cancelled() || self.shared.has_error() {
            self.complete_invocation(n, slot, seq, false);
            return;
        }

        // 契约类型校验(在本槽上)。类型不符宁可报错,也不让算子按错误类型解读内存。
        let ok = match self.check_input_types(n, slot) {
            Err(e) => self.on_node_error(n, slot, e),
            Ok(()) => {
                let rc = self.call_kernel(n, slot, KernelPhase::Process);
                let ctx = unsafe { node.ctx_slot(slot) };
                if node.is_source() {
                    if ctx.source_yield.is_some() {
                        node.source_yield_count.fetch_add(1, Ordering::Relaxed);
                    }
                    if ctx.source_done {
                        node.source_done.store(true, Ordering::SeqCst);
                        node.source_waiting.store(false, Ordering::SeqCst);
                        node.source_wait_reason.store(0, Ordering::Relaxed);
                        node.source_wake_deadline_us.store(0, Ordering::Relaxed);
                        node.sched
                            .lock()
                            .expect("scheduler lock poisoned")
                            .source_reschedule = None;
                    } else {
                        let rate_delay = node.min_period.and_then(|period| {
                            let last = node.last_fire.lock().expect("last_fire lock poisoned");
                            last.and_then(|started| period.checked_sub(started.elapsed()))
                        });
                        let reschedule = match (ctx.source_yield, rate_delay) {
                            (Some(yield_delay), Some(rate_delay)) => Some(SourceReschedule {
                                delay: yield_delay.max(rate_delay),
                                reason: SourceWaitReason::RateAndYield,
                            }),
                            (Some(delay), None) => Some(SourceReschedule {
                                delay,
                                reason: SourceWaitReason::Yield,
                            }),
                            (None, Some(delay)) => Some(SourceReschedule {
                                delay,
                                reason: SourceWaitReason::Rate,
                            }),
                            (None, None) => None,
                        };
                        if let Some(reschedule) = reschedule {
                            node.source_waiting.store(true, Ordering::SeqCst);
                            node.source_wait_reason.store(
                                match reschedule.reason {
                                    SourceWaitReason::Rate => 1,
                                    SourceWaitReason::Yield => 2,
                                    SourceWaitReason::RateAndYield => 3,
                                },
                                Ordering::Relaxed,
                            );
                            node.sched
                                .lock()
                                .expect("scheduler lock poisoned")
                                .source_reschedule = Some(reschedule);
                        }
                    }
                } else if ctx.source_yield.is_some() && rc == 0 {
                    return self.complete_invocation(
                        n,
                        slot,
                        seq,
                        self.on_node_error(
                            n,
                            slot,
                            Error::Kernel(format!(
                                "[{}] source_yield is only valid for source nodes",
                                node.name
                            )),
                        ),
                    );
                }
                if let Err(e) = self.finish_callback(n, slot, rc) {
                    self.on_node_error(n, slot, e)
                } else {
                    if self.basic_stats() {
                        node.stats.processed.fetch_add(1, Ordering::Relaxed);
                    }
                    true
                }
            }
        };
        self.complete_invocation(n, slot, seq, ok);
    }

    /// 调用完成:按 `seq` 顺序刷新输出并释放槽。保证下游看到的时间戳单调 ——
    /// 即使后面的时间戳先算完,也要等前面的先刷。
    /// 算子失败时按本节点的 [`OnError`] 分流。返回值是给 `complete_invocation` 的 `ok`:
    /// **`true` 表示「走刷新路径」**(而非「成功」)。
    ///
    /// `Skip` 之所以返回 `true`,是因为刷新路径才会**推进下游时间戳边界** ——
    /// staging 已被 `discard_staging` 清空,于是 `flush_one` 落到「无产出」分支,
    /// 自动 `propagate_bound(input_ts + 1)`。这正是 `Filter` 丢包时依赖的同一套机制。
    /// 不推进边界的话下游会永远等这一刻,等于把一帧出错升级成整图卡死。
    pub(super) fn on_node_error(&self, n: NodeId, slot: usize, e: Error) -> bool {
        let node = &self.nodes[n];
        let before = node.stats.errors.fetch_add(1, Ordering::Relaxed);
        match node.on_error {
            OnError::Abort => {
                self.shared.record_error(e);
                false // 丢弃产出,不刷新;has_error 置位后调度不再放行 → 全图终止
            }
            OnError::Skip => {
                // 有损行为绝不静默:计数(node_stats().errors)+ 打 WARN。
                // 指数退避,避免每帧都错时刷爆日志(与 note_dropped 同法)。
                let after = before + 1;
                if before == 0 || after.is_power_of_two() {
                    runtime::log_warn(&format!(
                        "node `{}`: skipping a failed packet (on_error=skip), {} so far: {}",
                        node.name, after, e
                    ));
                }
                // 清掉这一包可能已写了一半的产出,再走刷新路径(仅为推进边界)。
                unsafe { node.ctx_slot(slot) }.discard_staging();
                true
            }
        }
    }

    pub(super) fn complete_invocation(&self, n: NodeId, slot: usize, seq: u64, ok: bool) {
        let node = &self.nodes[n];
        if self.full_stats() {
            self.propagate_output_ingress(n, slot);
        }
        // 算子回调已经返回，后续刷新只依赖 staging / next_bounds / input_ts。
        // 立即释放本次输入引用；否则本调用若因顺序刷新或内部背压暂存，已经投递到
        // 下游的同一 payload 仍会被上游 Context 持有，使下游 CoW 静默复制。
        unsafe { node.ctx_slot(slot) }.clear_inputs();
        // 登记结果;当前无人刷新则由本线程担任刷新者。
        //
        // **快路**:重排缓冲为空、本次恰好就是待刷新序号、且当前无人刷新 —— 直接接手,
        // 不必经 `pending_flush`。`max_in_flight == 1`(默认)时这条恒成立:同一时刻只有
        // 一次调用在飞,`seq` 必然等于 `next_flush_seq`。避免每次调用一次 BTreeMap
        // 插入 + 删除(perf 实测这对增删连带堆分配约占 5~6%)。
        let mut first: Option<(usize, bool)> = None;
        let be_flusher = {
            let mut s = node.sched.lock().expect("scheduler lock poisoned");
            if !s.flushing
                && s.blocked_flush.is_none()
                && s.pending_flush.is_empty()
                && seq == s.next_flush_seq
            {
                s.flushing = true;
                first = Some((slot, ok));
                true
            } else {
                s.pending_flush.insert(seq, (slot, ok));
                if s.flushing {
                    false
                } else {
                    s.flushing = true;
                    true
                }
            }
        };
        if be_flusher {
            self.drive_invocation_flushes(n, first);
        }
        self.finish(n);
    }

    pub(super) fn propagate_output_ingress(&self, n: NodeId, slot: usize) {
        let node = &self.nodes[n];
        let ctx = unsafe { node.ctx_slot(slot) };
        let mut ingress = ctx
            .inputs
            .iter()
            .filter_map(|pkt| pkt.as_ref().map(Packet::ingress_us))
            .filter(|value| *value != 0)
            .min()
            .unwrap_or_else(|| self.epoch_us());
        for batch in &ctx.input_batches {
            for pkt in batch {
                let value = pkt.ingress_us();
                if value != 0 {
                    ingress = ingress.min(value);
                }
            }
        }
        for packets in &ctx.staging {
            for pkt in packets {
                pkt.mark_ingress_us(ingress);
            }
        }
    }

    /// Source 的输出必须先按序刷新并释放槽，之后才能安排下一次延迟唤醒。
    pub(super) fn schedule_source_resumption(&self, n: NodeId) {
        let node = &self.nodes[n];
        if !node.is_source() || !node.source_waiting.load(Ordering::SeqCst) {
            return;
        }
        if self.shared.is_cancelled()
            || self.shared.has_error()
            || !matches!(self.state(), State::Running | State::Draining)
        {
            node.source_waiting.store(false, Ordering::SeqCst);
            node.source_wait_reason.store(0, Ordering::Relaxed);
            node.source_wake_deadline_us.store(0, Ordering::Relaxed);
            node.sched
                .lock()
                .expect("scheduler lock poisoned")
                .source_reschedule = None;
            return;
        }
        let reschedule = {
            let mut sched = node.sched.lock().expect("scheduler lock poisoned");
            if sched.in_flight != 0 || sched.blocked_flush.is_some() || sched.flushing {
                return;
            }
            sched.source_reschedule.take()
        };
        let Some(reschedule) = reschedule else {
            return;
        };
        let generation = node.source_wake_generation.fetch_add(1, Ordering::SeqCst) + 1;
        node.source_wake_deadline_us.store(
            self.epoch_us()
                .saturating_add(reschedule.delay.as_micros().min(i64::MAX as u128) as i64)
                .saturating_add(1),
            Ordering::Relaxed,
        );
        if !self.executors[node.executor].submit_source_wake(n, generation, reschedule.delay) {
            node.source_waiting.store(false, Ordering::SeqCst);
            node.source_wait_reason.store(0, Ordering::Relaxed);
            node.source_wake_deadline_us.store(0, Ordering::Relaxed);
        }
        self.notify_activity();
    }

    /// 契约声明的输入类型校验。类型不符宁可报错,也不让算子按错误类型解读内存。
    pub(super) fn check_input_types(&self, n: NodeId, slot: usize) -> Result<()> {
        let node = &self.nodes[n];
        crate::invocation::check_inputs(unsafe { node.ctx_slot(slot) }, &node.input_types)
    }

    /// 算子暂存输出的类型校验。必须在离开回调后、派发前统一做,因为 C/C++/Python 的
    /// `emit` ABI 是 `void`:不能依赖算子检查返回值。放在这里也能覆盖源节点、图输出、
    /// `close` 产出以及所有语言的算子。
    pub(super) fn finish_callback(&self, n: NodeId, slot: usize, status: i32) -> Result<()> {
        let node = &self.nodes[n];
        crate::invocation::finish(unsafe { node.ctx_slot(slot) }, &node.output_types, status)
    }

    /// 把时间戳边界推给某条边的所有消费者,并重扫其就绪性。
    pub(super) fn propagate_bound(&self, edge: EdgeId, bound: Timestamp) {
        let consumers: Vec<(NodeId, usize)> = self.edges[edge].consumers.clone();
        for (node, port) in consumers {
            self.nodes[node].advance_bound(port, bound);
            self.schedule_node(node);
        }
        self.publish_bound(edge, bound);
    }

    /// 把单调推进的边界发布给显式订阅者。事件编码为 `payload=None` 的空包，
    /// timestamp 即新边界；普通订阅者完全不受影响。
    pub(super) fn publish_bound(&self, edge_id: EdgeId, bound: Timestamp) {
        let edge = &self.edges[edge_id];
        if !edge.has_timestamp_bound_subscriber.load(Ordering::Relaxed) {
            #[cfg(debug_assertions)]
            if let Err(message) = Self::advance_published_bound(edge, bound) {
                self.shared.record_error(Error::Kernel(message));
                self.notify_activity();
            }
            return;
        }
        match Self::advance_published_bound(edge, bound) {
            Ok(true) => {}
            Ok(false) => return,
            Err(message) => {
                self.shared.record_error(Error::Kernel(message));
                self.notify_activity();
                return;
            }
        }

        let event = Packet::empty().at(bound);
        let pollers = edge
            .pollers
            .lock()
            .expect("poller list lock poisoned")
            .clone();
        let mut any = false;
        for poller in &pollers {
            if poller.observe_timestamp_bounds {
                any |= poller.push(self, event.clone());
            }
        }
        if any {
            self.notify_activity();
        }

        let observers = edge
            .observers
            .lock()
            .expect("observer list lock poisoned")
            .clone();
        for observer in &observers {
            let subscribed = match observer {
                Observer::C {
                    observe_timestamp_bounds,
                    ..
                }
                | Observer::Rust {
                    observe_timestamp_bounds,
                    ..
                } => *observe_timestamp_bounds,
            };
            if subscribed && !self.invoke_observer(edge_id, observer, &event) {
                break;
            }
        }
    }

    /// 调用算子回调(在指定 context 槽上)。**调用期间不持有任何引擎锁**(R1),
    /// 并记录耗时以便定位卡死。可被并发调用(不同槽),故 `process` 必须可重入。
    pub(super) fn call_kernel(&self, n: NodeId, slot: usize, phase: KernelPhase) -> i32 {
        let node = &self.nodes[n];
        if self.full_stats() {
            crate::packet::begin_cow_copy_scope();
        }
        // 直接交出 UnsafeCell 内部指针:不构造 Rust 引用,故与回调内
        // 从该指针造出的 `&mut Context` 不冲突(该槽此刻由本调用独占持有)。
        let ctx_cell = node.ctxs[slot].get();
        let ctx_ptr = ctx_cell as *mut c_void;
        // 记账全走原子:改造前这里每次调用要拿 2 次 running_timing 锁 + 1 次 stats 锁
        // (再加 run_node 里的 processed 一次)。R1 要求「调算子时不持任何引擎锁」——
        // 原子天然满足,也顺带把 4 对 mutex 从每包热路径上去掉了。
        // 仅 full 统计读取时钟:`Instant::now()` + 末尾的 `elapsed()` 是每次
        // process 两次时钟读。
        // 一次时钟读两用:既作本次耗时起点,也作「本节点开始在跑」的时刻。
        let started = if self.full_stats() {
            Some(Instant::now())
        } else {
            None
        };
        if node.stats.in_flight.fetch_add(1, Ordering::Relaxed) == 0 {
            if let Some(t) = started {
                let since_epoch = t.saturating_duration_since(self.epoch).as_micros() as i64;
                node.stats.started_us.store(since_epoch, Ordering::Relaxed);
            }
        }

        // Source rate 只记录本次实际开始时刻；完成后由延迟唤醒节流，不在 worker 内 sleep。
        if matches!(phase, KernelPhase::Process) && node.min_period.is_some() {
            *node.last_fire.lock().expect("last_fire lock poisoned") = Some(Instant::now());
        }

        // 安全性:ctx_ptr 来自本槽的 UnsafeCell,该槽此刻独占。
        let _buffer_pool = crate::buffer_pool::enter(self.shared.buffer_pool.clone());
        let rc = unsafe {
            match phase {
                KernelPhase::Open => node.kernel.open(ctx_ptr),
                KernelPhase::Process => node.kernel.process(ctx_ptr),
                KernelPhase::Close => node.kernel.close(ctx_ptr),
            }
        };
        if self.full_stats() {
            let cow = crate::packet::end_cow_copy_scope();
            if matches!(phase, KernelPhase::Process) {
                node.stats
                    .cow_copies
                    .fetch_add(cow.copies, Ordering::Relaxed);
                node.stats.cow_bytes.fetch_add(cow.bytes, Ordering::Relaxed);
            }
        }

        // 归零时**不清** started_us:读侧按 in_flight > 0 判断是否在跑,
        // 故无需清零,也就不存在「清零」与「新一次开始」互相覆盖的竞争。
        node.stats.in_flight.fetch_sub(1, Ordering::Relaxed);
        let Some(t0) = started else { return rc }; // 计时关闭:统计与 watchdog 都不适用
        let us = t0.elapsed().as_micros() as i64;
        // 逐次调用 trace:记录本次回调的 span(所有阶段,不只 Process)。仅在开启时;
        // 关闭时 record_trace 内部立即返回,且上面若非 full 也不会读到这里。
        if self.shared.trace_enabled() {
            let start_us = t0.saturating_duration_since(self.epoch).as_micros() as i64;
            // input_ts = 本次激活的对齐时间戳。回调只读它、且本槽此刻独占,故安全读;
            // Open/Close 阶段可能是 UNSET 哨兵。
            let input_ts = unsafe { (*ctx_cell).input_ts.0 };
            let tphase = match phase {
                KernelPhase::Open => crate::trace::TracePhase::Open,
                KernelPhase::Process => crate::trace::TracePhase::Process,
                KernelPhase::Close => crate::trace::TracePhase::Close,
            };
            self.shared
                .record_trace(n as u32, tphase, start_us, us, input_ts);
        }
        if matches!(phase, KernelPhase::Process) {
            node.stats.total_us.fetch_add(us, Ordering::Relaxed);
            node.stats.max_us.fetch_max(us, Ordering::Relaxed);
            node.stats.record_latency(us.max(0) as u64);
        }
        let wd = self.shared.config.watchdog_ms;
        if wd > 0 && us as u64 > wd * 1000 {
            runtime::log_warn(&format!(
                "node `{}`: one {:?} took {} ms, exceeding watchdog {} ms",
                node.name,
                phase,
                us / 1000,
                wd
            ));
        }
        rc
    }
}

#[derive(Debug, Clone, Copy)]
pub(super) enum KernelPhase {
    Open,
    Process,
    Close,
}

#[cfg(all(test, debug_assertions))]
mod tests {
    use super::*;

    fn packet(timestamp: i64) -> Packet {
        Packet::from_i64(1).at(Timestamp(timestamp))
    }

    #[test]
    fn internal_output_timestamps_must_be_monotonic_within_flush() {
        let edge = Edge::new("out".into());
        GraphInner::check_output_monotonic(
            &edge,
            &[packet(10), packet(10), packet(11), packet(11)],
        )
        .unwrap();
        assert_eq!(*edge.last_sent.lock().unwrap(), Timestamp(11));
    }

    #[test]
    fn duplicate_internal_output_timestamps_across_flushes_are_rejected() {
        let edge = Edge::new("out".into());
        GraphInner::check_output_monotonic(&edge, &[packet(10)]).unwrap();
        // dispatch publishes this implicit bound after every non-empty flush.
        assert!(GraphInner::advance_published_bound(&edge, Timestamp(11)).unwrap());
        let error = GraphInner::check_output_monotonic(&edge, &[packet(10)]).unwrap_err();
        assert!(error.contains("behind published bound 11"));
    }

    #[test]
    fn regressing_internal_output_timestamps_are_rejected() {
        let edge = Edge::new("out".into());
        let error =
            GraphInner::check_output_monotonic(&edge, &[packet(10), packet(9)]).unwrap_err();
        assert!(error.contains("timestamps must be monotonic"));
    }

    #[test]
    fn output_data_can_equal_the_published_bound() {
        let edge = Edge::new("out".into());
        assert!(GraphInner::advance_published_bound(&edge, Timestamp(11)).unwrap());
        GraphInner::check_output_monotonic(&edge, &[packet(11)]).unwrap();
        assert!(GraphInner::advance_published_bound(&edge, Timestamp(12)).unwrap());
    }

    #[test]
    fn output_data_behind_the_published_bound_is_rejected() {
        let edge = Edge::new("out".into());
        assert!(GraphInner::advance_published_bound(&edge, Timestamp(11)).unwrap());
        let error = GraphInner::check_output_monotonic(&edge, &[packet(10)]).unwrap_err();
        assert!(error.contains("behind published bound"));
    }

    #[test]
    fn advancing_bound_may_equal_last_data_timestamp() {
        let edge = Edge::new("out".into());
        GraphInner::check_output_monotonic(&edge, &[packet(10)]).unwrap();
        assert!(GraphInner::advance_published_bound(&edge, Timestamp(10)).unwrap());
        assert!(!GraphInner::advance_published_bound(&edge, Timestamp(10)).unwrap());
        GraphInner::check_output_monotonic(&edge, &[packet(11)]).unwrap();
    }

    #[test]
    fn advancing_bound_cannot_precede_last_data() {
        let edge = Edge::new("out".into());
        GraphInner::check_output_monotonic(&edge, &[packet(10)]).unwrap();
        let error = GraphInner::advance_published_bound(&edge, Timestamp(9)).unwrap_err();
        assert!(error.contains("precedes last data timestamp"));
    }

    #[test]
    fn lower_or_duplicate_bounds_remain_ignored() {
        let edge = Edge::new("out".into());
        assert!(GraphInner::advance_published_bound(&edge, Timestamp(11)).unwrap());
        assert!(!GraphInner::advance_published_bound(&edge, Timestamp(11)).unwrap());
        assert!(!GraphInner::advance_published_bound(&edge, Timestamp(10)).unwrap());
        GraphInner::check_output_monotonic(&edge, &[packet(11)]).unwrap();
        assert!(!GraphInner::advance_published_bound(&edge, Timestamp(11)).unwrap());
        assert!(GraphInner::advance_published_bound(&edge, Timestamp(12)).unwrap());
    }
}

#[cfg(test)]
mod dispatch_tests {
    use super::*;
    use crate::kernel_api::{register_kernel, Kernel, KernelContract, KernelCtx};
    use std::sync::{mpsc, Once};
    use std::time::{Duration, Instant};

    #[derive(Default)]
    struct FixedSizeRaceSink;

    impl Kernel for FixedSizeRaceSink {
        fn get_contract(contract: &mut KernelContract) {
            contract.input_any(0);
            contract.input_any(1);
        }

        fn process(&mut self, _context: &mut KernelCtx) -> Result<()> {
            Ok(())
        }
    }

    fn fixed_size_graph() -> (Graph, Arc<GraphInner>, EdgeId) {
        static ONCE: Once = Once::new();
        ONCE.call_once(|| register_kernel::<FixedSizeRaceSink>("FixedSizeRaceSink").unwrap());
        let graph = Graph::from_yaml(
            r#"
executors: [{name: host, type: DelegatingExecutor}]
nodes:
  - name: sink
    kernel: FixedSizeRaceSink
    executor: host
    input_ports: [a, b]
    input_policy: {type: fixed_size, capacity: 1}
input_ports: [a, b]
"#,
        )
        .unwrap();
        let inner = Arc::clone(&graph.inner);
        let edge = inner
            .edges
            .iter()
            .position(|edge| edge.name == "a")
            .unwrap();
        (graph, inner, edge)
    }

    #[test]
    fn fixed_size_dispatch_takes_consumer_sched_before_queue() {
        let (_graph, inner, edge) = fixed_size_graph();
        let node = &inner.nodes[0];
        let queue = node.input_queues[0].lock().unwrap();
        let (started_tx, started_rx) = mpsc::channel();
        let dispatch_inner = Arc::clone(&inner);
        let worker = std::thread::spawn(move || {
            started_tx.send(()).unwrap();
            dispatch_inner.dispatch(edge, &[Packet::from_i64(1).at(Timestamp(0))]);
        });
        started_rx.recv().unwrap();

        // A destructive dispatch must take sched before waiting for the queue.
        // Holding the queue makes that ordering observable without a test hook.
        let deadline = Instant::now() + Duration::from_secs(1);
        let mut sched_was_held = false;
        while Instant::now() < deadline {
            if node.sched.try_lock().is_err() {
                sched_was_held = true;
                break;
            }
            std::thread::yield_now();
        }

        drop(queue);
        worker.join().unwrap();
        assert!(
            sched_was_held,
            "fixed-size dispatch must acquire consumer sched before the input queue"
        );
    }
}
