//! 逐次调用的执行 trace:有界事件环 + Chrome Trace 导出。
//!
//! 默认关闭(`config.trace_capacity == 0`)。开启时,每次算子回调(Open/Process/Close)记
//! 一条 span 进有界环 —— 环满丢最旧,故内存有界。可经 [`to_chrome_trace_json`] 导出成
//! chrome://tracing / perfetto 可读的 "Trace Event Format"(complete `"X"` 事件:含 `ts` +
//! `dur`),从而看到「哪个节点在什么时刻、在哪个线程上跑了多久」的时间线 —— 这是聚合统计
//! (总时长/最大/百分位)回答不了的。
//!
//! 并发:多个 worker 线程并发记录,整个环用一把 `Mutex` 保护。trace 是调试/剖析模式,这点
//! 争用可接受,换来的是显然正确、tsan 干净。**关闭时热路径零开销** —— `GraphShared::trace`
//! 为 `None` 时,scheduler 连时钟都不读(见 `call_kernel`)。

use std::collections::{HashMap, VecDeque};
use std::fmt::Write as _;
use std::sync::Mutex;
use std::thread::ThreadId;

use crate::timestamp::Timestamp;

/// 算子回调阶段。
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum TracePhase {
    Open,
    Process,
    Close,
}

impl TracePhase {
    pub fn as_str(self) -> &'static str {
        match self {
            TracePhase::Open => "open",
            TracePhase::Process => "process",
            TracePhase::Close => "close",
        }
    }
}

/// 一条执行 span。时间均相对图 epoch,单位微秒。
#[derive(Clone, Copy, Debug)]
pub struct TraceEvent {
    /// 节点索引(导出时解析成节点名/算子名)。
    pub node: u32,
    pub phase: TracePhase,
    /// 该图内稳定分配的小整数线程号(chrome 的泳道 tid)。
    pub tid: u32,
    /// 相对图 epoch 的起始微秒。
    pub start_us: i64,
    /// 本次回调时长(微秒)。
    pub dur_us: i64,
    /// 本次激活的对齐时间戳原值。Open 阶段是 `Unstarted`、Close 阶段是 `Done`,都不是流内
    /// 值 —— 导出时按名字记(见 [`to_chrome_trace_json`]),不然会是贴着 `i64::MIN/MAX` 的数。
    pub input_ts: i64,
}

struct ThreadSlot {
    id: Option<ThreadId>,
    refs: usize,
}

struct Inner {
    events: VecDeque<TraceEvent>,
    capacity: usize,
    tids: HashMap<ThreadId, u32>,
    slots: Vec<ThreadSlot>,
    free_slots: Vec<u32>,
}

impl Inner {
    fn retain_thread(&mut self, id: ThreadId) -> u32 {
        if let Some(&tid) = self.tids.get(&id) {
            self.slots[tid as usize].refs += 1;
            return tid;
        }

        let tid = if let Some(tid) = self.free_slots.pop() {
            let slot = &mut self.slots[tid as usize];
            debug_assert!(slot.id.is_none());
            slot.id = Some(id);
            slot.refs = 1;
            tid
        } else {
            let tid = u32::try_from(self.slots.len()).expect("trace thread lane count exceeds u32");
            self.slots.push(ThreadSlot {
                id: Some(id),
                refs: 1,
            });
            tid
        };
        self.tids.insert(id, tid);
        tid
    }

    fn release_thread(&mut self, tid: u32) {
        let slot = &mut self.slots[tid as usize];
        debug_assert!(slot.refs > 0);
        slot.refs -= 1;
        if slot.refs == 0 {
            let id = slot.id.take().expect("active trace thread slot has no id");
            self.tids.remove(&id);
            self.free_slots.push(tid);
        }
    }
}

/// 有界 trace 事件环(FIFO,满了丢最旧)。
pub struct TraceRing {
    inner: Mutex<Inner>,
}

impl TraceRing {
    /// 建一个容量为 `capacity` 条的环。每条 [`TraceEvent`] 40 字节,线程元数据也只保留仍被
    /// 环内事件引用的线程,故 `capacity` 同时决定事件与线程元数据的内存上限(如 4096 条
    /// ≈ 160 KB 事件)。引擎只在 `trace_capacity > 0` 时构造,但本构造器是公开 API,故 `0`
    /// 按 `1` 处理 —— 关键是任何输入下都必须有界。
    pub fn new(capacity: usize) -> Self {
        Self {
            inner: Mutex::new(Inner {
                events: VecDeque::with_capacity(capacity.min(1024)),
                capacity: capacity.max(1),
                tids: HashMap::new(),
                slots: Vec::new(),
                free_slots: Vec::new(),
            }),
        }
    }

    /// 记一条 span。满了丢最旧。线程号在仍有事件引用它时保持稳定;最后一跳事件被淘汰后
    /// 回收该泳道号,供后续线程复用,因此线程元数据不会随历史线程总数增长。
    pub fn record(&self, node: u32, phase: TracePhase, start_us: i64, dur_us: i64, input_ts: i64) {
        let id = std::thread::current().id();
        let mut g = self.inner.lock().expect("trace ring poisoned");
        if g.events.len() >= g.capacity {
            let evicted = g
                .events
                .pop_front()
                .expect("trace ring is non-empty when full");
            g.release_thread(evicted.tid);
        }
        let tid = g.retain_thread(id);
        g.events.push_back(TraceEvent {
            node,
            phase,
            tid,
            start_us,
            dur_us,
            input_ts,
        });
    }

    /// 当前环内容的快照(**不清空**:环自身有界,可多次导出)。
    pub fn snapshot(&self) -> Vec<TraceEvent> {
        let g = self.inner.lock().expect("trace ring poisoned");
        g.events.iter().copied().collect()
    }

    /// 清空(供图 reset 重跑;事件、线程号映射一并归零,容量不变)。
    pub fn clear(&self) {
        let mut g = self.inner.lock().expect("trace ring poisoned");
        g.events.clear();
        g.tids.clear();
        g.slots.clear();
        g.free_slots.clear();
    }
}

/// 把 JSON 字符串值需要转义的字符转义(引号/反斜杠/控制字符)。节点名/算子名由宿主定,
/// 可能含任意字符,故必须转义,否则产出的不是合法 JSON。
fn push_json_escaped(out: &mut String, s: &str) {
    out.push('"');
    for c in s.chars() {
        match c {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            c if (c as u32) < 0x20 => {
                let _ = write!(out, "\\u{:04x}", c as u32);
            }
            c => out.push(c),
        }
    }
    out.push('"');
}

/// 把 span 导出成 Chrome Trace Event Format(chrome://tracing / perfetto 可直接打开)。
///
/// `labels[node]` = `(节点名, 算子名)`。产出 complete `"X"` 事件,时间单位微秒,`pid = 1`,
/// `tid` 为环内线程号,并为每条泳道补一条 `"M"` 元事件命名 —— 没有它查看器只显示裸 tid
/// 数字,而「哪个线程」正是这个视图的看点。
///
/// 手写 JSON 而非用 `serde_json`(它本就是本 crate 的依赖):一次导出可能上万条 span,直接
/// 写字符串省掉为每条 span 建中间 `Value` 树的开销。
pub fn to_chrome_trace_json(events: &[TraceEvent], labels: &[(String, String)]) -> String {
    let mut out = String::with_capacity(128 + events.len() * 128);
    out.push_str("{\"traceEvents\":[");
    let mut first = true;

    // ---- 泳道命名:每条出现过的 tid 一条 thread_name 元事件 ----
    let mut tids: Vec<u32> = events.iter().map(|e| e.tid).collect();
    tids.sort_unstable();
    tids.dedup();
    for tid in tids {
        if first {
            first = false;
            out.push_str(
                "{\"name\":\"process_name\",\"ph\":\"M\",\"pid\":1,\
                 \"args\":{\"name\":\"lm-flow graph\"}},",
            );
        } else {
            out.push(',');
        }
        let _ = write!(
            out,
            "{{\"name\":\"thread_name\",\"ph\":\"M\",\"pid\":1,\"tid\":{tid},\
             \"args\":{{\"name\":\"worker {tid}\"}}}}"
        );
    }

    // ---- span 本体 ----
    for e in events {
        if first {
            first = false;
        } else {
            out.push(',');
        }
        let (node_name, kernel_name) = labels
            .get(e.node as usize)
            .map(|(n, k)| (n.as_str(), k.as_str()))
            .unwrap_or(("<unknown>", ""));
        out.push('{');
        out.push_str("\"name\":");
        push_json_escaped(&mut out, node_name);
        out.push_str(",\"cat\":");
        push_json_escaped(&mut out, e.phase.as_str());
        out.push_str(",\"ph\":\"X\",\"pid\":1,\"tid\":");
        let _ = write!(out, "{}", e.tid);
        out.push_str(",\"ts\":");
        let _ = write!(out, "{}", e.start_us);
        out.push_str(",\"dur\":");
        let _ = write!(out, "{}", e.dur_us.max(0));
        out.push_str(",\"args\":{\"kernel\":");
        push_json_escaped(&mut out, kernel_name);
        out.push_str(",\"phase\":");
        push_json_escaped(&mut out, e.phase.as_str());
        out.push_str(",\"input_ts\":");
        let ts = Timestamp(e.input_ts);
        if ts.is_range_value() {
            let _ = write!(out, "{}", e.input_ts);
        } else {
            // 哨兵(Unset/Unstarted/PreStream/PostStream/Done…)贴着 i64::MIN/MAX,原样导出
            // 会在查看器里显示成 -9223372036854775806 这种天文数字。用 Timestamp 既有的
            // Display 记成名字,一眼看出是哪个哨兵 —— Open/Close 阶段拿到的就是它们。
            push_json_escaped(&mut out, &ts.to_string());
        }
        out.push_str("}}");
    }
    out.push_str("],\"displayTimeUnit\":\"ms\"}");
    out
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::{mpsc, Arc, Barrier};

    #[test]
    fn ring_is_bounded_and_drops_oldest() {
        let ring = TraceRing::new(2);
        ring.record(0, TracePhase::Process, 0, 5, 100);
        ring.record(1, TracePhase::Process, 10, 5, 200);
        ring.record(2, TracePhase::Process, 20, 5, 300);
        let snap = ring.snapshot();
        assert_eq!(snap.len(), 2, "capacity 2 keeps only 2");
        assert_eq!(snap[0].node, 1, "oldest (node 0) was evicted");
        assert_eq!(snap[1].node, 2);
    }

    #[test]
    fn thread_metadata_is_bounded_by_capacity() {
        const CAPACITY: usize = 4;
        const THREADS: usize = 128;
        let ring = Arc::new(TraceRing::new(CAPACITY));
        let barrier = Arc::new(Barrier::new(THREADS + 1));
        let mut handles = Vec::with_capacity(THREADS);

        // Keep every thread alive until all have recorded, so their ThreadIds are distinct.
        for node in 0..THREADS {
            let ring = Arc::clone(&ring);
            let barrier = Arc::clone(&barrier);
            handles.push(std::thread::spawn(move || {
                barrier.wait();
                ring.record(node as u32, TracePhase::Process, 0, 1, 0);
                barrier.wait();
            }));
        }
        barrier.wait();
        barrier.wait();
        for handle in handles {
            handle.join().unwrap();
        }

        assert_eq!(ring.snapshot().len(), CAPACITY);
        let g = ring.inner.lock().unwrap();
        assert_eq!(g.tids.len(), CAPACITY, "only live lanes retain ThreadIds");
        assert_eq!(
            g.slots.len(),
            CAPACITY,
            "lane storage is bounded by capacity"
        );
        assert_eq!(
            g.slots.iter().filter(|slot| slot.id.is_some()).count(),
            CAPACITY,
            "active lane count is bounded by capacity"
        );
        assert!(g.free_slots.is_empty(), "all retained events occupy lanes");
        assert_eq!(
            g.slots.iter().map(|slot| slot.refs).sum::<usize>(),
            CAPACITY
        );
    }

    #[test]
    fn lane_ids_are_stable_until_last_event_is_evicted() {
        let ring = Arc::new(TraceRing::new(2));
        let barrier = Arc::new(Barrier::new(5));

        let (tx_a, rx_a) = mpsc::channel();
        let ring_a = Arc::clone(&ring);
        let barrier_a = Arc::clone(&barrier);
        let a = std::thread::spawn(move || {
            ring_a.record(0, TracePhase::Process, 0, 1, 0);
            ring_a.record(1, TracePhase::Process, 0, 1, 0);
            tx_a.send(()).unwrap();
            barrier_a.wait();
        });
        rx_a.recv().unwrap();
        assert_eq!(
            ring.snapshot().iter().map(|e| e.tid).collect::<Vec<_>>(),
            vec![0, 0]
        );

        let (tx_b, rx_b) = mpsc::channel();
        let ring_b = Arc::clone(&ring);
        let barrier_b = Arc::clone(&barrier);
        let b = std::thread::spawn(move || {
            ring_b.record(2, TracePhase::Process, 0, 1, 0);
            tx_b.send(()).unwrap();
            barrier_b.wait();
        });
        rx_b.recv().unwrap();
        {
            let g = ring.inner.lock().unwrap();
            assert_eq!(g.slots[0].refs, 1, "A still owns lane 0 after one eviction");
            assert_eq!(g.slots[1].refs, 1, "B receives a different lane");
        }
        assert_eq!(
            ring.snapshot().iter().map(|e| e.tid).collect::<Vec<_>>(),
            vec![0, 1]
        );

        let (tx_c, rx_c) = mpsc::channel();
        let ring_c = Arc::clone(&ring);
        let barrier_c = Arc::clone(&barrier);
        let c = std::thread::spawn(move || {
            ring_c.record(3, TracePhase::Process, 0, 1, 0);
            tx_c.send(()).unwrap();
            barrier_c.wait();
        });
        rx_c.recv().unwrap();
        assert_eq!(
            ring.snapshot().iter().map(|e| e.tid).collect::<Vec<_>>(),
            vec![1, 0]
        );
        {
            let g = ring.inner.lock().unwrap();
            assert_eq!(
                g.tids.len(),
                2,
                "A's ThreadId is released after its last event"
            );
            assert_eq!(g.slots[0].refs, 1, "C reuses A's former lane");
            assert_eq!(g.slots[1].refs, 1, "B's lane remains active");
        }

        let (tx_d, rx_d) = mpsc::channel();
        let ring_d = Arc::clone(&ring);
        let barrier_d = Arc::clone(&barrier);
        let d = std::thread::spawn(move || {
            ring_d.record(4, TracePhase::Process, 0, 1, 0);
            tx_d.send(()).unwrap();
            barrier_d.wait();
        });
        rx_d.recv().unwrap();
        let snap = ring.snapshot();
        assert_eq!(snap.iter().map(|e| e.node).collect::<Vec<_>>(), vec![3, 4]);
        assert_eq!(snap.iter().map(|e| e.tid).collect::<Vec<_>>(), vec![0, 1]);

        barrier.wait();
        for handle in [a, b, c, d] {
            handle.join().unwrap();
        }
    }

    #[test]
    fn clear_resets_events_and_tids() {
        let ring = TraceRing::new(4);
        ring.record(0, TracePhase::Open, 0, 1, 0);
        ring.clear();
        assert!(ring.snapshot().is_empty());
        {
            let g = ring.inner.lock().unwrap();
            assert!(g.tids.is_empty());
            assert!(g.slots.is_empty());
            assert!(g.free_slots.is_empty());
        }
        // 清空后线程号重新从 0 开始
        ring.record(0, TracePhase::Process, 0, 1, 0);
        assert_eq!(ring.snapshot()[0].tid, 0);
    }

    #[test]
    fn chrome_json_escapes_and_wraps() {
        let events = vec![TraceEvent {
            node: 0,
            phase: TracePhase::Process,
            tid: 3,
            start_us: 12,
            dur_us: 34,
            input_ts: 1000,
        }];
        let labels = vec![("no\"de".to_string(), "Kern\\el".to_string())];
        let json = to_chrome_trace_json(&events, &labels);
        assert!(json.starts_with("{\"traceEvents\":["));
        assert!(json.contains("\"ts\":12"));
        assert!(json.contains("\"dur\":34"));
        assert!(json.contains("\"tid\":3"));
        assert!(json.contains("no\\\"de"), "name quote escaped");
        assert!(json.contains("Kern\\\\el"), "kernel backslash escaped");
        assert!(json.contains("\"input_ts\":1000"));
    }

    #[test]
    fn lanes_get_named_and_empty_stays_valid() {
        // 每条泳道一条 thread_name 元事件,否则查看器只显示裸 tid 数字。
        let ev = |tid| TraceEvent {
            node: 0,
            phase: TracePhase::Process,
            tid,
            start_us: 0,
            dur_us: 1,
            input_ts: 7,
        };
        let labels = vec![("n".to_string(), "K".to_string())];
        let json = to_chrome_trace_json(&[ev(0), ev(2), ev(0)], &labels);
        assert!(json.contains("\"process_name\""), "进程名: {json}");
        assert_eq!(
            json.matches("\"thread_name\"").count(),
            2,
            "两条泳道各一条,重复 tid 不重复发: {json}"
        );
        assert!(
            json.contains("\"name\":\"worker 2\""),
            "泳道 2 命名: {json}"
        );

        // 没有 span 时不得凭空产出元事件,仍是合法空 trace。
        let empty = to_chrome_trace_json(&[], &labels);
        assert!(
            empty.contains("\"traceEvents\":[]"),
            "空 trace 不带元事件: {empty}"
        );
    }

    #[test]
    fn sentinel_input_ts_exports_as_a_name() {
        // Open/Close 阶段的 input_ts 是贴着 i64::MIN/MAX 的哨兵,原样导出是天文数字。
        let ev = |ts: Timestamp| TraceEvent {
            node: 0,
            phase: TracePhase::Open,
            tid: 0,
            start_us: 0,
            dur_us: 1,
            input_ts: ts.0,
        };
        let labels = vec![("n".to_string(), "K".to_string())];

        let json = to_chrome_trace_json(&[ev(Timestamp::unstarted())], &labels);
        assert!(
            json.contains("\"input_ts\":\"Unstarted\""),
            "哨兵应记成名字: {json}"
        );
        assert!(
            !json.contains(&format!("{}", i64::MIN + 1)),
            "不该出现天文数字: {json}"
        );

        let json = to_chrome_trace_json(&[ev(Timestamp::done())], &labels);
        assert!(json.contains("\"input_ts\":\"Done\""), "Done: {json}");

        // 普通流内时间戳仍是数字(供查看器按数值筛选)。
        let json = to_chrome_trace_json(&[ev(Timestamp(42))], &labels);
        assert!(json.contains("\"input_ts\":42"), "普通值仍为数字: {json}");
    }

    #[test]
    fn zero_capacity_ring_stays_bounded() {
        // `TraceRing::new` 是公开 API,故 0 是可达输入(引擎自己只在 >0 时构造)。
        // `capacity.max(1)` 就是为它兜底:必须仍然有界,不能无限增长。
        let ring = TraceRing::new(0);
        for i in 0..5 {
            ring.record(i, TracePhase::Process, 0, 1, 0);
        }
        assert_eq!(ring.snapshot().len(), 1, "0 容量按 1 处理,仍然有界");
    }
}
