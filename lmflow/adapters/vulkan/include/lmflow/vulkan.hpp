/*
 * vulkan.hpp —— 可选 Vulkan compute adapter:让连续的 GPU 段把中间结果留在设备上。
 *
 * **不属于 ABI,也不是 core 的依赖。** 只有需要 GPU 的算子才 include 本文件;
 * 引擎与 flow.h / flow.hpp 均不依赖 Vulkan,所以没装 Vulkan 也能编译整个 core。
 *
 * 与 adapters/opencl 是**同一形态**(Context::Shared / Image / Upload / Download /
 * EnqueueUnary),把一个算子从一边移植到另一边是机械工作。刻意做成两个独立的 payload
 * 类型而不是统一抽象,因为 compute shader 本身就是后端特有的(OpenCL C 源码 vs SPIR-V),
 * 统一类型只会掩盖一个掩盖不了的差异;而类型分开还顺带保证**一张图不可能混用两种后端**
 * —— 接错在建图期就被端口类型校验拒绝。
 *
 * 与 OpenCL 版的三处实质差异:
 *
 *   1. `EnqueueUnary` 收的是**已编译的 SPIR-V 字节**,不是源码 —— adapter 不该把
 *      glslang/shaderc 拖进依赖。VkShaderModule / pipeline / descriptor layout 按
 *      (SPIR-V, entry) 缓存,与 OpenCL 侧缓存 cl_program 对称。
 *
 *   2. 同步点是**时间线信号量**上的一个值,而不是 cl_event。全部工作走同一队列、同一条
 *      时间线:每次提交等待上一个值、签发下一个值,于是 GPU→GPU 由设备侧串联,
 *      **CPU 线程不阻塞**;只有 Download 做主机侧等待。
 *
 *   3. 显存要自己选堆。若存在同时 DEVICE_LOCAL 且 HOST_VISIBLE 的内存类型,上传/下载
 *      直接映射,**零拷贝**;否则 Upload 与 Download 各自退回 staging buffer + 队列拷贝
 *      (Upload:host→staging→device;Download:device→staging→host),两侧对称。完整
 *      GPU→CPU 回路在这类设备上也可用,`VkDownload` 不再有 Open 期门禁。
 *
 *      ⚠ 别把「否则」读成「独显」。判据只是「**存不存在**这样一个内存类型」。
 *      **已实测**:18 台移动 GPU 与 llvmpipe 全部存在,故一律走映射路径。
 *      **尚属推断**(手头独显驱动坏着,无法在 Vulkan 层面证实):经典独显即便没有
 *      Resizable BAR 也应暴露一个 —— 那个传统 256 MB 的 PCIe BAR 窗口(ReBAR 改变的是
 *      它多大,不是它在不在);旁证是本机 RTX 5080 的 BAR1 可调范围为 64 MB…16 GB。
 *      若该推断成立,staging 分支的触发条件就是「设备完全没有 DEVICE_LOCAL|HOST_VISIBLE
 *      类型」,比「独显」窄得多;若不成立,则独显会走 staging,那条路的重要性要重估。
 *      拿到一台驱动正常的独显时,请以实测为准(详见 Upload 里的标注)。
 *
 *      staging 两条路的**代码逻辑**可在统一内存设备上被强制执行并逐字节校验:置环境变量
 *      `LMFLOW_VK_FORCE_STAGING=1`(见 detail::ForceStagingForTest),CI 的 lavapipe 即
 *      覆盖 device→staging→host 拷贝、时间线同步与延迟回收。但「真有一台没有该内存类型的
 *      设备」这一**硬件前置条件**仍未实测 —— 触发它需要真机。
 *
 *      独显上真正要留意的反而是另一件事:既然会挑中那个 host-visible 类型,所有中间
 *      compute buffer 就都落进 BAR 窗口 —— 无 ReBAR 时只有 256 MB(几个 24 MB 的中间
 *      buffer 就能吃满),而且 compute 读写它要过 PCIe,比纯 VRAM 慢。这一条**尚未在
 *      真独显上测过**。
 *
 * 算子注册:本文件只提供算子**类**,不做注册 —— 在你自己的**某一个** .cc 里写
 *
 *   using VkUploadKernel   = lmflow::vk::UploadKernel;
 *   using VkDownloadKernel = lmflow::vk::DownloadKernel;
 *   LMFLOW_REGISTER_KERNEL_AS(VkUploadKernel,   "VkUpload")
 *   LMFLOW_REGISTER_KERNEL_AS(VkDownloadKernel, "VkDownload")
 *
 * 以免头文件被多个 TU 包含时重复注册。必须先起别名:该宏会把类型名拼进标识符
 * (`LMFlowReg_##T`),带 `::` 的限定名无法通过。
 *
 * ---- Android:需要 API level ≥ 31 ----
 *
 * 上面第 2 点那套时间线信号量是 **Vulkan 1.2 core**,而 Android 的 NDK 为每个 API level
 * 提供各自的 `libvulkan.so` 存根,低版本**不导出**这些入口。实测(NDK r27c):
 *
 *   API 21–23   连 libvulkan.so 都没有(Vulkan 自 API 24 才进 NDK)
 *   API 24–27   有库,但缺 vkGetPhysicalDeviceFeatures2 与两个时间线函数
 *   API 28–30   有 vkGetPhysicalDeviceFeatures2,仍缺时间线函数
 *   API 31+     vkWaitSemaphores / vkGetSemaphoreCounterValue 齐全 ✓
 *
 * 所以在 Android 上链接本 adapter,`ANDROID_PLATFORM` 必须 ≥ **android-31**;否则是
 * **链接期**失败(`undefined symbol: vkWaitSemaphores`),不是运行期回退。注意这比仓库
 * 其它 Android 产物的基线高:`cross-android` 的 core 构建与 examples/android 的 JNI
 * 示例都用 android-21 —— 那些不含本 adapter,不受影响。
 *
 * 这里要分清两件**不同**的事,别混为一谈:
 *
 *   编译期底线 —— 由 NDK 存根导出哪些符号决定,就是上面那张表(≥ android-31)。
 *   运行期可用 —— 由设备的**驱动**决定,与编译时选的 API level 无关。
 *
 * 后者是 `HasTimelineSemaphore` 与构造函数末尾那两道闸门在管的,判据也在那里说明:
 * `timelineSemaphore` 特性位在 18 台真机上**恒为 TRUE**,一台都没报过 FALSE,所以它
 * 单独用毫无鉴别力;`apiVersion >= 1.2` 与 `vkGetDeviceProcAddr` 才管用。
 * 那两道闸门是**为了不崩**(否则会跳空指针),不是为了降低编译期底线 —— 换掉特性查询
 * 一点也降不了底线:三个符号里查询只占一个,另外两个(`vkWaitSemaphores` 在
 * WaitTimeline、`vkGetSemaphoreCounterValue` 在 ReclaimCompletedLocked)是运行期真在
 * 干活的时间线 API,没有 1.0 等价物,低版本存根里照样缺席,链接照样失败。
 *
 * 顺带记一条容易走弯路的:1.0 的 `vkGetPhysicalDeviceFeatures`(那个固定结构)**无论
 * 如何都读不出** timeline 支持 —— `timelineSemaphore` 只存在于
 * `...TimelineSemaphoreFeatures` / `...Vulkan12Features`,而这两个结构只能经 `Features2`
 * 的 pNext 链取到。能替代它的是 `vkGetPhysicalDeviceProperties` 的 `apiVersion`。
 *
 * 真正能降编译期底线的只有**运行期取符号**(`vkGetInstanceProcAddr` /
 * `vkGetDeviceProcAddr` 取全部三个并**通过指针调用**),那样编译期不链接任何 1.1/1.2
 * 入口。本 adapter 目前只用 procAddr 做**检测**,没有改成通过指针调用,所以底线仍是
 * android-31。走 `VK_KHR_timeline_semaphore` 扩展也不行:`vkWaitSemaphoresKHR` 之类
 * 在低版本存根里同样缺席,一样得动态取。
 */
#ifndef LMFLOW_VULKAN_HPP_
#define LMFLOW_VULKAN_HPP_

#include <vulkan/vulkan.h>

#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include <lmflow/flow.hpp>

namespace lmflow {
namespace vk {

/// Image 支持的最大维数,与 OpenCL adapter 一致。
constexpr int kMaxNdim = 4;

/// 单个元素的字节数。直接用 C ABI 自带的表(未知 dtype 返回 0),不在 adapter 里另抄一份
/// —— 抄的那份此前漏了 LMFLOW_DTYPE_I64 与 LMFLOW_DTYPE_F16,遇到就抛。
inline size_t DtypeSize(int32_t dtype) {
  const size_t size = lmflow_dtype_size(dtype);
  if (size == 0) {
    throw std::invalid_argument("flow/vk: dtype has no known element size");
  }
  return size;
}

namespace detail {

/// 退出作用域时执行清理;清理本身不得抛出,避免异常展开/析构期间 terminate。
template <typename F>
class ScopeGuard {
 public:
  explicit ScopeGuard(F&& fn) : fn_(std::forward<F>(fn)) {}
  ~ScopeGuard() noexcept {
    if (!active_) return;
    try {
      fn_();
    } catch (...) {
      // 清理路径必须保持 noexcept;原始异常继续向外传播。
    }
  }
  ScopeGuard(const ScopeGuard&) = delete;
  ScopeGuard& operator=(const ScopeGuard&) = delete;
  void Release() noexcept { active_ = false; }

 private:
  F fn_;
  bool active_ = true;
};

template <typename F>
auto MakeScopeGuard(F&& fn) {
  return ScopeGuard<std::decay_t<F>>(std::forward<F>(fn));
}

inline size_t CheckedMultiply(size_t lhs, size_t rhs, const char* what) {
  if (rhs != 0 && lhs > std::numeric_limits<size_t>::max() / rhs) {
    throw std::overflow_error(std::string("flow/vk: ") + what + " overflows size_t");
  }
  return lhs * rhs;
}

}  // namespace detail

inline void Check(VkResult status, const char* what) {
  if (status != VK_SUCCESS) {
    throw std::runtime_error(std::string("flow/vk: ") + what + " failed with VkResult " +
                             std::to_string(static_cast<int>(status)));
  }
}

class Image;

/// 进程级共享的设备上下文。
///
/// 生命周期挂在**进程**上,而不是图上 —— 宿主若把参数烤进图、参数一变即重建图,
/// 图级所有权会导致每次重建都重造设备并重建 pipeline。Image 各自持有一份 shared_ptr,
/// 因此上下文不会早于仍存活的设备内存被销毁。
class Context {
 public:
  Context(const Context&) = delete;
  Context& operator=(const Context&) = delete;

  ~Context() { Destroy(); }

  static const std::shared_ptr<Context>& Shared() {
    static const std::shared_ptr<Context> shared{new Context()};
    return shared;
  }

  VkDevice device() const { return device_; }
  VkPhysicalDevice physical_device() const { return physical_; }
  VkQueue queue() const { return queue_; }

  /// 是否存在同时 DEVICE_LOCAL 且 HOST_VISIBLE 的内存类型。
  ///
  /// ARM 统一内存与软件实现为真 —— 此时上传/下载直接映射,不需要 staging。
  bool unified_memory() const { return unified_memory_; }

  /// 当前物理设备的 compute dispatch 上限。
  const VkPhysicalDeviceLimits& compute_limits() const { return properties_.limits; }

  /// 单队列 + 单时间线,故「分配命令缓冲 + 记录 + 提交」整段由这把锁保护。
  ///
  /// 注意:正因为只有一条队列且提交串行,**每线程 command pool 在这里买不到东西** ——
  /// 那是引入多队列/并行记录之后才需要的。这里用一个池并由本锁保护,更简单也更少资源。
  std::mutex& submit_mutex() { return submit_mutex_; }

  /// 没有匹配类型时的返回值(`FindMemoryTypeOrNone`)。
  static constexpr uint32_t kNoMemoryType = UINT32_MAX;

  /// 找第一个满足 `want` 的内存类型;没有则返回 `kNoMemoryType`,不抛。
  /// 用于「优先某属性、允许退而求其次」的两段式选择。
  uint32_t FindMemoryTypeOrNone(uint32_t type_bits, VkMemoryPropertyFlags want) const {
    for (uint32_t i = 0; i < memory_properties_.memoryTypeCount; ++i) {
      if ((type_bits & (1u << i)) == 0) continue;
      if ((memory_properties_.memoryTypes[i].propertyFlags & want) == want) return i;
    }
    return kNoMemoryType;
  }

  uint32_t FindMemoryType(uint32_t type_bits, VkMemoryPropertyFlags want) const {
    const uint32_t index = FindMemoryTypeOrNone(type_bits, want);
    if (index == kNoMemoryType) {
      throw std::runtime_error("flow/vk: no memory type satisfies the requested properties");
    }
    return index;
  }

  /// 某内存类型的属性位。零拷贝下载要据此判断映射出的内存是否 HOST_CACHED ——
  /// 未缓存/写合并内存(独显的 PCIe BAR 窗口就是这种)交给下游 CPU 算子读,
  /// 每次访存都走总线,比一次 bulk memcpy 慢得多,那种设备上必须退回拷贝路径。
  VkMemoryPropertyFlags memory_type_flags(uint32_t index) const {
    return index < memory_properties_.memoryTypeCount
               ? memory_properties_.memoryTypes[index].propertyFlags
               : 0;
  }

  /// 一块可复用的 buffer(staging 或计算 buffer)。
  ///
  /// `capacity` 是创建时 `VkBufferCreateInfo::size` 的值 —— **不是** `requirements.size`。
  /// 复用门槛必须按 buffer 大小判断:`vkCmdCopyBuffer` 的 region 和 `VK_WHOLE_SIZE` 的
  /// descriptor range 都由 buffer 大小约束,而规范允许 `requirements.size > info.size`。
  /// 若按内存大小放行,就会把一个更小的 VkBuffer 当成更大的用 —— 越界拷贝加过短的
  /// descriptor,而且这在不做 padding 的驱动上完全看不出来(实测 CI 的 lavapipe 对 11 种
  /// 尺寸 padding 恒为 0)。内存侧不必担心:它按 `requirements.size` 分配,必然 >= `capacity`。
  ///
  /// `type_index` 是挑中的内存类型。计算 buffer 靠它重推 host 可见性等标志并参与匹配;
  /// staging 恒为 HOST_VISIBLE|HOST_COHERENT,记录下来只为对称。
  struct BufferSlot {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize capacity = 0;
    uint32_t type_index = 0;
  };

  /// 一个空闲 buffer 池。staging 与计算 buffer 各一个实例,共用下面的
  /// `TryAcquireLocked` / `RecycleLocked` —— 淘汰策略这类容易写错的逻辑只此一份。
  struct BufferPool {
    std::vector<BufferSlot> slots;
    VkDeviceSize bytes = 0;    ///< slots 里 capacity 之和
    uint64_t allocations = 0;  ///< 未命中而新建的次数
    uint64_t reuses = 0;       ///< 命中复用的次数
  };

  /// 池的两个上限,都是**天花板而非目标**:池只持有实际被归还过的 buffer。
  ///
  /// 条目数挡住句柄与 `vkAllocateMemory` 次数的累积(后者受 `maxMemoryAllocationCount`
  /// 限制);字节数挡住大帧下的常驻内存 —— 8 个 24MB 的帧就是 192MB,对移动端不可忽略,
  /// 而单看条目数对此毫无感知。两者取先到者。
  static constexpr size_t kMaxPooledSlots = 8;
  static constexpr VkDeviceSize kMaxPooledBytes = VkDeviceSize{256} << 20;

  /// 池的命中统计。稳态尺寸下 `allocations` 应当停止增长 —— 这是池化唯一的收益指标,
  /// 测试据此断言(见 adapters/vulkan/tests/pool_test.cc)。
  struct PoolStats {
    uint64_t allocations = 0;
    uint64_t reuses = 0;
    size_t slots = 0;
    VkDeviceSize bytes = 0;
  };
  PoolStats staging_pool_stats() {
    std::lock_guard<std::mutex> guard(submit_mutex_);
    return StatsOf(staging_pool_);
  }
  PoolStats image_pool_stats() {
    std::lock_guard<std::mutex> guard(submit_mutex_);
    return StatsOf(image_pool_);
  }

  /// 延迟回收项对其 buffer 的处置方式。
  enum class Reclaim : uint8_t {
    kDestroy,  ///< 直接销毁(非池化路径;`RetireLocked` 的默认)
    kStaging,  ///< 归还 staging 池
    kImage,    ///< 归还计算 buffer 池
  };

  /// 一次 dispatch 用完就要回收的资源。按时间线值延迟回收,**不做主机等待**。
  struct Retired {
    uint64_t value = 0;
    VkCommandBuffer command_buffer = VK_NULL_HANDLE;
    VkDescriptorSet descriptor_set = VK_NULL_HANDLE;
    /// 待处置的 buffer。`reclaim` 决定是销毁还是归还哪个池 —— 归还的安全性与销毁**同源**,
    /// 都由「时间线值已过 ⇒ GPU 用完」保证,故池化不引入新的 use-after-free 面。
    /// 一次性的 command buffer / descriptor set 无论哪种都照常销毁。
    BufferSlot slot;
    Reclaim reclaim = Reclaim::kDestroy;
  };

  /// 登记「等这个时间线值过了就能释放」。调用方须持有 submit_mutex()。
  void RetireLocked(const Retired& retired) noexcept {
    try {
      retired_.push_back(retired);
      return;
    } catch (...) {
      // 登记表分配失败:同步等待后直接处置;若等待也失败,宁可泄漏也不能在 GPU
      // 仍使用时释放资源。该路径只发生在宿主内存耗尽等异常情况下。
    }
    if (retired.value != 0) {
      VkSemaphoreWaitInfo wait{};
      wait.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
      wait.semaphoreCount = 1;
      wait.pSemaphores = &timeline_;
      wait.pValues = &retired.value;
      if (vkWaitSemaphores(device_, &wait, UINT64_MAX) != VK_SUCCESS) return;
    }
    DisposeRetiredLocked(retired);
  }

  /// 从 `pool` 里 best-fit 取一块容量 >= `bytes` 且满足 `match` 的空闲 buffer。命中返回 true
  /// 并写 `*out`(该 buffer 已出池、为本次调用私有,故调用方可在锁外映射/读写它 —— 它既不在
  /// 池里也不在 retired_ 里,别的线程碰不到)。调用方须持有 submit_mutex()。
  template <class Match>
  bool TryAcquireLocked(BufferPool& pool, VkDeviceSize bytes, Match match, BufferSlot* out) {
    size_t best = SIZE_MAX;
    for (size_t i = 0; i < pool.slots.size(); ++i) {
      const BufferSlot& slot = pool.slots[i];
      if (slot.capacity < bytes || !match(slot)) continue;
      if (best == SIZE_MAX || slot.capacity < pool.slots[best].capacity) best = i;
    }
    if (best == SIZE_MAX) return false;
    *out = pool.slots[best];
    pool.bytes -= out->capacity;
    pool.slots[best] = pool.slots.back();
    pool.slots.pop_back();
    ++pool.reuses;
    return true;
  }

  /// 把一块 buffer 归还 `pool`。调用方须持有 submit_mutex()。
  ///
  /// 超限时淘汰**容量最小的那一个** —— 有可能正是刚归还的这个,那也对。反过来(无条件丢掉
  /// 新来者、留住已有的那几个)在尺寸单调增长的负载下会让池彻底失效:池被一堆再也匹配不上的
  /// 小 buffer 占满,每个新的大 buffer 一归还就被销毁,于是既永不命中、又白占着内存。
  void RecycleLocked(BufferPool& pool, const BufferSlot& slot) noexcept {
    try {
      pool.slots.push_back(slot);
    } catch (...) {
      // 池只是优化;登记失败时直接销毁已完成资源,绝不能向析构路径抛出。
      DestroySlot(slot);
      return;
    }
    pool.bytes += slot.capacity;
    while (pool.slots.size() > kMaxPooledSlots || pool.bytes > kMaxPooledBytes) {
      size_t smallest = 0;
      for (size_t i = 1; i < pool.slots.size(); ++i) {
        if (pool.slots[i].capacity < pool.slots[smallest].capacity) smallest = i;
      }
      pool.bytes -= pool.slots[smallest].capacity;
      DestroySlot(pool.slots[smallest]);
      pool.slots[smallest] = pool.slots.back();
      pool.slots.pop_back();
    }
  }

  void DestroySlot(const BufferSlot& slot) {
    if (slot.buffer) vkDestroyBuffer(device_, slot.buffer, nullptr);
    if (slot.memory) vkFreeMemory(device_, slot.memory, nullptr);
  }

  /// 取一个容量 >= `bytes` 的 host-visible|coherent staging buffer:优先从池里 best-fit
  /// 复用一个空闲项,没有合适的才新建(usage = TRANSFER_SRC|TRANSFER_DST,故**一个池同时
  /// 服务 Upload(host→staging→device)与 Download(device→staging→host)**)。这样在真独显 /
  /// `LMFLOW_VK_FORCE_STAGING` 下,稳态尺寸的上传/回读不再每帧 `vkCreateBuffer +
  /// vkAllocateMemory`(后者受 `maxMemoryAllocationCount` 限制)。调用方须持有 submit_mutex()。
  ///
  /// 注意未命中时 `vkCreateBuffer`/`vkAllocateMemory` 是**在 submit_mutex_ 里**执行的,而这把
  /// 锁序列化整个进程的队列提交(Context 是进程级单例)。稳态命中时只是一次池查找,可忽略;
  /// 但尺寸每帧变化的负载会把一次驱动分配塞进全局临界区。真要消除得拆成「锁外分配、进锁登记」,
  /// 代价是多一次加锁和更绕的所有权交接 —— 目前没有实测证据表明值得。
  BufferSlot AcquireStagingLocked(VkDeviceSize bytes) {
    BufferSlot slot;
    // staging 一律 HOST_VISIBLE|HOST_COHERENT,无需按内存类型匹配。
    if (TryAcquireLocked(staging_pool_, bytes, [](const BufferSlot&) { return true; }, &slot)) {
      return slot;
    }
    slot.capacity = bytes;
    auto cleanup = detail::MakeScopeGuard([&] { DestroySlot(slot); });
    VkBufferCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    info.size = bytes;
    info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    Check(vkCreateBuffer(device_, &info, nullptr, &slot.buffer), "vkCreateBuffer");
    VkMemoryRequirements requirements{};
    vkGetBufferMemoryRequirements(device_, slot.buffer, &requirements);
    slot.type_index = FindMemoryType(
        requirements.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateInfo allocate{};
    allocate.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocate.allocationSize = requirements.size;
    allocate.memoryTypeIndex = slot.type_index;
    Check(vkAllocateMemory(device_, &allocate, nullptr, &slot.memory), "vkAllocateMemory");
    Check(vkBindBufferMemory(device_, slot.buffer, slot.memory, 0), "vkBindBufferMemory");
    ++staging_pool_.allocations;
    cleanup.Release();
    return slot;
  }

  /// 登记「等 `value` 过了就把这块 staging **归还池**」(而非销毁),连同其一次性命令缓冲。
  /// 与 `RetireLocked` 同一套延迟回收,故归还也晚于所有在途工作。调用方须持有 submit_mutex()。
  void RetireStagingLocked(uint64_t value, VkCommandBuffer command_buffer,
                           const BufferSlot& slot) noexcept {
    Retired retired;
    retired.value = value;
    retired.command_buffer = command_buffer;
    retired.slot = slot;
    retired.reclaim = Reclaim::kStaging;
    RetireLocked(retired);
  }

  /// 从计算 buffer 池 best-fit 取一块容量 >= `bytes`、且 host 可见性与 `want_host_visible`
  /// 一致的 buffer。没有合适的返回 false,调用方自行创建。调用方须持有 submit_mutex()。
  bool TryAcquireImageLocked(VkDeviceSize bytes, bool want_host_visible, BufferSlot* out) {
    const auto match = [this, want_host_visible](const BufferSlot& slot) {
      return ((memory_type_flags(slot.type_index) & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0) ==
             want_host_visible;
    };
    return TryAcquireLocked(image_pool_, bytes, match, out);
  }

  /// 记一次计算 buffer 的新建(未命中池)。**自行加锁** —— 与 staging 不同,计算 buffer 的
  /// `vkCreateBuffer`/`vkAllocateMemory` 刻意留在 submit_mutex_ 之外(见 Image::Allocate),
  /// 所以调用点没有持锁。
  void NoteImageAllocation() {
    std::lock_guard<std::mutex> guard(submit_mutex_);
    ++image_pool_.allocations;
  }

  /// 登记「等 `value` 过了就把这块计算 buffer **归还池**」(而非销毁),连同其一次性
  /// command buffer / descriptor set。与 `RetireLocked` 同一套延迟回收,故归还也晚于所有
  /// 在途工作。调用方须持有 submit_mutex()。
  void RetireImageLocked(uint64_t value, VkCommandBuffer command_buffer,
                         VkDescriptorSet descriptor_set, const BufferSlot& slot) noexcept {
    Retired retired;
    retired.value = value;
    retired.command_buffer = command_buffer;
    retired.descriptor_set = descriptor_set;
    retired.slot = slot;
    retired.reclaim = Reclaim::kImage;
    RetireLocked(retired);
  }

  /// 回收所有已完成的登记项。调用方须持有 submit_mutex()。
  void ReclaimCompletedLocked() {
    uint64_t completed = 0;
    if (vkGetSemaphoreCounterValue(device_, timeline_, &completed) != VK_SUCCESS) return;
    ReclaimUpTo(completed);
  }

  /// 阻塞到某个时间线值完成 —— 只在 Download(GPU→CPU 边界)使用。
  void WaitTimeline(uint64_t value) const {
    if (value == 0) return;
    VkSemaphoreWaitInfo wait{};
    wait.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
    wait.semaphoreCount = 1;
    wait.pSemaphores = &timeline_;
    wait.pValues = &value;
    Check(vkWaitSemaphores(device_, &wait, UINT64_MAX), "vkWaitSemaphores");
  }

  struct Program {
    VkShaderModule module = VK_NULL_HANDLE;
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
  };

  /// 取一个编译好的 compute pipeline;按 (SPIR-V, entry, push 常量大小) 缓存。
  ///
  /// 缓存在进程级上下文里,所以图重建会命中,不会重复建 pipeline(毫秒级)。
  const Program& ProgramFor(const uint32_t* spirv, size_t spirv_words, const std::string& entry,
                           uint32_t push_constant_bytes) {
    std::lock_guard<std::mutex> guard(cache_mutex_);
    std::string key(reinterpret_cast<const char*>(spirv), spirv_words * sizeof(uint32_t));
    key += '\0';
    key += entry;
    key += '\0';
    key += std::to_string(push_constant_bytes);
    auto cached = programs_.find(key);
    if (cached != programs_.end()) return cached->second;

    Program program;
    auto cleanup = detail::MakeScopeGuard([&] { DestroyProgram(program); });
    VkShaderModuleCreateInfo module_info{};
    module_info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    module_info.codeSize = spirv_words * sizeof(uint32_t);
    module_info.pCode = spirv;
    Check(vkCreateShaderModule(device_, &module_info, nullptr, &program.module),
          "vkCreateShaderModule");

    VkDescriptorSetLayoutBinding bindings[2]{};
    for (uint32_t i = 0; i < 2; ++i) {
      bindings[i].binding = i;
      bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
      bindings[i].descriptorCount = 1;
      bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo set_info{};
    set_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    set_info.bindingCount = 2;
    set_info.pBindings = bindings;
    Check(vkCreateDescriptorSetLayout(device_, &set_info, nullptr, &program.set_layout),
          "vkCreateDescriptorSetLayout");

    VkPushConstantRange push{};
    push.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    push.offset = 0;
    push.size = push_constant_bytes;
    VkPipelineLayoutCreateInfo layout_info{};
    layout_info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    layout_info.setLayoutCount = 1;
    layout_info.pSetLayouts = &program.set_layout;
    layout_info.pushConstantRangeCount = push_constant_bytes ? 1 : 0;
    layout_info.pPushConstantRanges = push_constant_bytes ? &push : nullptr;
    Check(vkCreatePipelineLayout(device_, &layout_info, nullptr, &program.pipeline_layout),
          "vkCreatePipelineLayout");

    VkComputePipelineCreateInfo pipeline_info{};
    pipeline_info.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    pipeline_info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    pipeline_info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pipeline_info.stage.module = program.module;
    pipeline_info.stage.pName = entry.c_str();
    pipeline_info.layout = program.pipeline_layout;
    Check(vkCreateComputePipelines(device_, VK_NULL_HANDLE, 1, &pipeline_info, nullptr,
                                   &program.pipeline),
          "vkCreateComputePipelines");

    auto inserted = programs_.emplace(std::move(key), program);
    if (!inserted.second) {
      cleanup.Release();
      DestroyProgram(program);
      return inserted.first->second;
    }
    cleanup.Release();
    return inserted.first->second;
  }

  /// 只分配命令缓冲(拷贝类提交不需要 descriptor set)。调用方须持有 submit_mutex()。
  void AllocateCommandLocked(VkCommandBuffer* command_buffer) {
    *command_buffer = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo command_info{};
    command_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    command_info.commandPool = command_pool_;
    command_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    command_info.commandBufferCount = 1;
    VkCommandBuffer allocated = VK_NULL_HANDLE;
    Check(vkAllocateCommandBuffers(device_, &command_info, &allocated),
          "vkAllocateCommandBuffers");
    *command_buffer = allocated;
  }

  /// 分配命令缓冲与 descriptor set。调用方须持有 submit_mutex()。
  void AllocateLocked(VkDescriptorSetLayout set_layout, VkCommandBuffer* command_buffer,
                      VkDescriptorSet* descriptor_set) {
    *command_buffer = VK_NULL_HANDLE;
    *descriptor_set = VK_NULL_HANDLE;
    VkCommandBuffer allocated_command = VK_NULL_HANDLE;
    AllocateCommandLocked(&allocated_command);
    auto cleanup = detail::MakeScopeGuard(
        [&] { FreeDispatchLocked(allocated_command, VK_NULL_HANDLE); });

    VkDescriptorSetAllocateInfo set_alloc{};
    set_alloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    set_alloc.descriptorPool = descriptor_pool_;
    set_alloc.descriptorSetCount = 1;
    set_alloc.pSetLayouts = &set_layout;
    VkDescriptorSet allocated = VK_NULL_HANDLE;
    Check(vkAllocateDescriptorSets(device_, &set_alloc, &allocated),
          "vkAllocateDescriptorSets");
    *command_buffer = allocated_command;
    *descriptor_set = allocated;
    cleanup.Release();
  }

  /// 释放一次性的 command buffer / descriptor set。调用方须持有 submit_mutex()。
  void FreeDispatchLocked(VkCommandBuffer command_buffer,
                          VkDescriptorSet descriptor_set) noexcept {
    if (command_buffer) vkFreeCommandBuffers(device_, command_pool_, 1, &command_buffer);
    if (descriptor_set) vkFreeDescriptorSets(device_, descriptor_pool_, 1, &descriptor_set);
  }

  /// 已签发的最大时间线值。任何**可能**引用某块显存的提交,其签发值都 ≤ 本值
  /// (提交与 Reset 同受 submit_mutex 保护,不会并发),故按本值登记延迟回收,
  /// 就能保证「归还晚于所有在途工作」。调用方须持有 submit_mutex()。
  uint64_t last_issued_locked() const { return timeline_value_; }

  /// 提交一个已记录好的命令缓冲:等待上一个时间线值,签发新值。
  /// 调用方须持有 submit_mutex()。返回本次签发的值。
  ///
  /// `wait_stage` 是**信号量等待的目的阶段掩码** —— 只有该掩码里的阶段才被 `wait_value`
  /// 挡住。compute dispatch 用默认的 COMPUTE_SHADER;而 device→staging 的**拷贝**提交必须
  /// 传 TRANSFER,否则那次 vkCmdCopyBuffer 不在 COMPUTE_SHADER 作用域内、根本不等生产者,
  /// 会读到半成品(见 Download 的 staging 分支)。
  uint64_t SubmitLocked(VkCommandBuffer command_buffer, uint64_t wait_value,
                        VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT) {
    const uint64_t signal_value = timeline_value_ + 1;
    VkTimelineSemaphoreSubmitInfo timeline{};
    timeline.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
    timeline.waitSemaphoreValueCount = wait_value ? 1 : 0;
    timeline.pWaitSemaphoreValues = wait_value ? &wait_value : nullptr;
    timeline.signalSemaphoreValueCount = 1;
    timeline.pSignalSemaphoreValues = &signal_value;

    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.pNext = &timeline;
    submit.waitSemaphoreCount = wait_value ? 1 : 0;
    submit.pWaitSemaphores = wait_value ? &timeline_ : nullptr;
    submit.pWaitDstStageMask = wait_value ? &wait_stage : nullptr;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &command_buffer;
    submit.signalSemaphoreCount = 1;
    submit.pSignalSemaphores = &timeline_;
    Check(vkQueueSubmit(queue_, 1, &submit, VK_NULL_HANDLE), "vkQueueSubmit");
    timeline_value_ = signal_value;
    return signal_value;
  }

 private:
  void DestroyProgram(const Program& program) noexcept {
    if (!device_) return;
    if (program.pipeline) vkDestroyPipeline(device_, program.pipeline, nullptr);
    if (program.pipeline_layout) vkDestroyPipelineLayout(device_, program.pipeline_layout, nullptr);
    if (program.set_layout) vkDestroyDescriptorSetLayout(device_, program.set_layout, nullptr);
    if (program.module) vkDestroyShaderModule(device_, program.module, nullptr);
  }

  void DisposeRetiredLocked(const Retired& retired) noexcept {
    FreeDispatchLocked(retired.command_buffer, retired.descriptor_set);
    switch (retired.reclaim) {
      case Reclaim::kStaging:
        if (retired.slot.buffer) RecycleLocked(staging_pool_, retired.slot);
        break;
      case Reclaim::kImage:
        if (retired.slot.buffer) RecycleLocked(image_pool_, retired.slot);
        break;
      case Reclaim::kDestroy:
        DestroySlot(retired.slot);
        break;
    }
  }

  void Destroy() noexcept {
    if (device_) {
      vkDeviceWaitIdle(device_);
      ReclaimUpTo(UINT64_MAX);
      // ReclaimUpTo 刚把所有过期 buffer 归还了两个池;设备已 idle,这里把池清空销毁。
      for (const BufferSlot& slot : staging_pool_.slots) DestroySlot(slot);
      staging_pool_.slots.clear();
      staging_pool_.bytes = 0;
      for (const BufferSlot& slot : image_pool_.slots) DestroySlot(slot);
      image_pool_.slots.clear();
      image_pool_.bytes = 0;
      for (auto& entry : programs_) {
        vkDestroyPipeline(device_, entry.second.pipeline, nullptr);
        vkDestroyPipelineLayout(device_, entry.second.pipeline_layout, nullptr);
        vkDestroyDescriptorSetLayout(device_, entry.second.set_layout, nullptr);
        vkDestroyShaderModule(device_, entry.second.module, nullptr);
      }
      programs_.clear();
      if (descriptor_pool_) {
        vkDestroyDescriptorPool(device_, descriptor_pool_, nullptr);
        descriptor_pool_ = VK_NULL_HANDLE;
      }
      if (command_pool_) {
        vkDestroyCommandPool(device_, command_pool_, nullptr);
        command_pool_ = VK_NULL_HANDLE;
      }
      if (timeline_) {
        vkDestroySemaphore(device_, timeline_, nullptr);
        timeline_ = VK_NULL_HANDLE;
      }
      vkDestroyDevice(device_, nullptr);
      device_ = VK_NULL_HANDLE;
    }
    if (instance_) {
      vkDestroyInstance(instance_, nullptr);
      instance_ = VK_NULL_HANDLE;
    }
  }

  class ConstructionGuard {
   public:
    explicit ConstructionGuard(Context* context) : context_(context) {}
    ~ConstructionGuard() {
      if (context_) context_->Destroy();
    }
    void Dismiss() { context_ = nullptr; }

   private:
    Context* context_;
  };

  Context() {
    ConstructionGuard guard(this);
    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    // 1.2 起时间线信号量进核心;本 adapter 依赖它做 GPU 侧串联。
    app.apiVersion = VK_API_VERSION_1_2;
    VkInstanceCreateInfo instance_info{};
    instance_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    instance_info.pApplicationInfo = &app;
    Check(vkCreateInstance(&instance_info, nullptr, &instance_), "vkCreateInstance");

    uint32_t device_count = 0;
    Check(vkEnumeratePhysicalDevices(instance_, &device_count, nullptr),
          "vkEnumeratePhysicalDevices");
    if (device_count == 0) throw std::runtime_error("flow/vk: no Vulkan physical device");
    std::vector<VkPhysicalDevice> devices(device_count);
    Check(vkEnumeratePhysicalDevices(instance_, &device_count, devices.data()),
          "vkEnumeratePhysicalDevices");

    // 优先独显/集显,退而接受软件实现(便于无 GPU 的 CI 也能验功能)。
    const VkPhysicalDeviceType preferred[] = {VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU,
                                              VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU,
                                              VK_PHYSICAL_DEVICE_TYPE_CPU};
    for (VkPhysicalDeviceType want : preferred) {
      for (VkPhysicalDevice candidate : devices) {
        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(candidate, &properties);
        if (properties.deviceType != want) continue;
        if (!FindComputeQueueFamily(candidate, &queue_family_)) continue;
        if (!HasTimelineSemaphore(candidate)) continue;
        physical_ = candidate;
        break;
      }
      if (physical_) break;
    }
    if (!physical_) {
      // 最后一搏:任意带 compute 队列且支持时间线信号量的设备。
      for (VkPhysicalDevice candidate : devices) {
        if (FindComputeQueueFamily(candidate, &queue_family_) &&
            HasTimelineSemaphore(candidate)) {
          physical_ = candidate;
          break;
        }
      }
    }
    if (!physical_) {
      throw std::runtime_error(
          "flow/vk: no device with a compute queue and timeline semaphore support");
    }
    vkGetPhysicalDeviceProperties(physical_, &properties_);

    const float priority = 1.0f;
    VkDeviceQueueCreateInfo queue_info{};
    queue_info.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    queue_info.queueFamilyIndex = queue_family_;
    queue_info.queueCount = 1;
    queue_info.pQueuePriorities = &priority;
    VkPhysicalDeviceTimelineSemaphoreFeatures timeline_features{};
    timeline_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES;
    timeline_features.timelineSemaphore = VK_TRUE;
    VkDeviceCreateInfo device_info{};
    device_info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    device_info.pNext = &timeline_features;
    device_info.queueCreateInfoCount = 1;
    device_info.pQueueCreateInfos = &queue_info;
    Check(vkCreateDevice(physical_, &device_info, nullptr, &device_), "vkCreateDevice");
    vkGetDeviceQueue(device_, queue_family_, 0, &queue_);

    // 最后一道闸门,也是**权威**判据:特性位与 apiVersion 都过了,仍要确认入口点真的接上。
    // 驱动只报告支持而不实现是真实存在的(见 HasTimelineSemaphore 的实测记录),而那种
    // 情况下继续跑就是在第一次 vkWaitSemaphores / vkGetSemaphoreCounterValue 时跳空指针。
    // 宁可在构造期带着可操作的消息失败。
    //
    // 注:改成**通过这些指针调用**还能顺带降低编译期 API 底线(见文件头 Android 一节),
    // 但那是另一件事;这里只做检测,不改调用方式。
    if (vkGetDeviceProcAddr(device_, "vkGetSemaphoreCounterValue") == nullptr ||
        vkGetDeviceProcAddr(device_, "vkWaitSemaphores") == nullptr) {
      vkDestroyDevice(device_, nullptr);
      device_ = VK_NULL_HANDLE;
      throw std::runtime_error(
          "flow/vk: the driver reports timeline semaphore support but does not provide "
          "vkWaitSemaphores / vkGetSemaphoreCounterValue; this adapter cannot run on it");
    }

    vkGetPhysicalDeviceMemoryProperties(physical_, &memory_properties_);
    unified_memory_ = false;
    for (uint32_t i = 0; i < memory_properties_.memoryTypeCount; ++i) {
      const VkMemoryPropertyFlags flags = memory_properties_.memoryTypes[i].propertyFlags;
      if ((flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) &&
          (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
        unified_memory_ = true;
        break;
      }
    }

    VkSemaphoreTypeCreateInfo semaphore_type{};
    semaphore_type.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
    semaphore_type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    semaphore_type.initialValue = 0;
    VkSemaphoreCreateInfo semaphore_info{};
    semaphore_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    semaphore_info.pNext = &semaphore_type;
    Check(vkCreateSemaphore(device_, &semaphore_info, nullptr, &timeline_), "vkCreateSemaphore");

    VkCommandPoolCreateInfo pool_info{};
    pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool_info.queueFamilyIndex = queue_family_;
    Check(vkCreateCommandPool(device_, &pool_info, nullptr, &command_pool_),
          "vkCreateCommandPool");

    VkDescriptorPoolSize size{};
    size.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    size.descriptorCount = kMaxSets * 2;
    VkDescriptorPoolCreateInfo descriptor_info{};
    descriptor_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    descriptor_info.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    descriptor_info.maxSets = kMaxSets;
    descriptor_info.poolSizeCount = 1;
    descriptor_info.pPoolSizes = &size;
    Check(vkCreateDescriptorPool(device_, &descriptor_info, nullptr, &descriptor_pool_),
          "vkCreateDescriptorPool");
    guard.Dismiss();
  }

  static bool FindComputeQueueFamily(VkPhysicalDevice device, uint32_t* family) {
    uint32_t count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(device, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    vkGetPhysicalDeviceQueueFamilyProperties(device, &count, families.data());
    for (uint32_t i = 0; i < count; ++i) {
      if (families[i].queueFlags & VK_QUEUE_COMPUTE_BIT) {
        *family = i;
        return true;
      }
    }
    return false;
  }

  /// 设备是否**真的**能用时间线信号量。
  ///
  /// ⚠ 不能只看特性位。18 台真机实测:`timelineSemaphore` 特性位**恒为 TRUE**,
  /// 一台都没报 FALSE —— 包括一台 `apiVersion` 只有 1.1、且
  /// `vkGetDeviceProcAddr("vkWaitSemaphores")` 返回 **NULL** 的 Adreno 710(SM6450)。
  /// 在那台机器上 `vkCreateDevice` 带着该特性也会**成功**,于是崩溃被推迟到第一次真调用:
  /// 平台 libvulkan 导出了符号、但派发表那一项是空的,于是跳到地址 0 → SIGSEGV
  /// (栈:vkGetSemaphoreCounterValue+16 ← Image::Reset)。
  ///
  /// 所以这里加 `apiVersion >= 1.2` 这道闸门:timeline semaphore 是 Vulkan 1.2 的 core
  /// 必备特性,实测在那 18 台上该判定与 procAddr 的可用性**完全一致**(唯一失败的机型
  /// 也正是唯一 apiVersion < 1.2 的)。构造函数末尾还会再验一次函数指针,那是权威判据。
  ///
  /// 同型号并不等价:SM6450 上的 Adreno 710 是 api 1.1(不可用),SM6435 上的同款是
  /// api 1.3(可用)—— 决定因素是驱动/平台版本,故机型白名单不可行,必须运行期判。
  static bool HasTimelineSemaphore(VkPhysicalDevice device) {
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(device, &properties);
    if (properties.apiVersion < VK_API_VERSION_1_2) return false;
    VkPhysicalDeviceTimelineSemaphoreFeatures timeline{};
    timeline.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES;
    VkPhysicalDeviceFeatures2 features{};
    features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    features.pNext = &timeline;
    vkGetPhysicalDeviceFeatures2(device, &features);
    return timeline.timelineSemaphore == VK_TRUE;
  }

  void ReclaimUpTo(uint64_t completed) noexcept {
    size_t i = 0;
    while (i < retired_.size()) {
      if (retired_[i].value > completed) {
        ++i;
        continue;
      }
      // 先摘除再处置:即使池化分配失败,也不会留下「句柄已释放」的陈旧登记项。
      Retired entry = retired_[i];
      retired_[i] = retired_.back();
      retired_.pop_back();
      DisposeRetiredLocked(entry);
    }
  }

  static constexpr uint32_t kMaxSets = 1024;

  VkInstance instance_ = VK_NULL_HANDLE;
  VkPhysicalDevice physical_ = VK_NULL_HANDLE;
  VkDevice device_ = VK_NULL_HANDLE;
  VkQueue queue_ = VK_NULL_HANDLE;
  uint32_t queue_family_ = 0;
  VkPhysicalDeviceMemoryProperties memory_properties_{};
  VkPhysicalDeviceProperties properties_{};
  bool unified_memory_ = false;
  VkSemaphore timeline_ = VK_NULL_HANDLE;
  uint64_t timeline_value_ = 0;
  VkCommandPool command_pool_ = VK_NULL_HANDLE;
  VkDescriptorPool descriptor_pool_ = VK_NULL_HANDLE;
  std::vector<Retired> retired_;
  /// 两个空闲 buffer 池(受 submit_mutex_ 保护,同 retired_)。上限见 kMaxPooledSlots /
  /// kMaxPooledBytes;acquire/recycle 实现见 TryAcquireLocked / RecycleLocked。
  BufferPool staging_pool_;
  BufferPool image_pool_;

  static PoolStats StatsOf(const BufferPool& pool) {
    return {pool.allocations, pool.reuses, pool.slots.size(), pool.bytes};
  }
  std::mutex submit_mutex_;
  std::mutex cache_mutex_;
  std::unordered_map<std::string, Program> programs_;
};

namespace detail {

/// 测试专用开关:环境变量 `LMFLOW_VK_FORCE_STAGING` 非空且不是 "0" 时,`Image::Allocate`
/// 把分配出来的 Image 一律**当作 device-only 显存对待**(host_visible/cached/coherent 置
/// 假),从而在统一内存设备上也能走到 staging 上传/回读路径。
///
/// 为什么需要它:staging 分支只在「设备完全没有 DEVICE_LOCAL|HOST_VISIBLE 内存类型」时
/// 才自然触发,而实测 18 台移动 GPU 与 llvmpipe/lavapipe **全都有**这样的类型,自然分配
/// 永远到不了 staging。这个缝把「走哪条路」与「设备支不支持」解耦,让 device→staging 的
/// 拷贝、时间线同步与延迟回收这**整套机器**能在统一内存设备(含 CI)上被真实执行、逐字节
/// 校验。它**只改变本 Image 如何被对待,不改底层显存类型** —— 底层仍是 host-visible,
/// 故拷贝照常成立,只是刻意不走直接映射。**它证明不了**「真独显上确实没有该内存类型」这一
/// 硬件前置条件;那仍需一台真机(见文件头第 3 点)。
inline bool ForceStagingForTest() {
  static const bool forced = [] {
    const char* value = std::getenv("LMFLOW_VK_FORCE_STAGING");
    return value != nullptr && value[0] != '\0' && !(value[0] == '0' && value[1] == '\0');
  }();
  return forced;
}

/// 强制 staging 生效时警告一次(每进程一次)。
///
/// 这是**编译进生产代码**的运行期开关,只靠环境变量关闭 —— 误设不会有任何功能异常,只是
/// 每帧多一次 staging 分配 + 一次额外拷贝 + 一次全同步,静默变慢。所以命中时必须留声。
/// 走 `cc.LogWarn`(即引擎的日志 sink)而不是 stderr:flow.h 明确「不设置回调则引擎静默、
/// 不抢占 stdout」,库直接往 stderr 写会破坏这条约定。也因此本函数需要一个 Context,
/// 只能从算子里调 —— `Image::Allocate` 是自由函数,拿不到。
inline void WarnIfForcedStaging(const lmflow::Context& cc) {
  if (!ForceStagingForTest()) return;
  static std::once_flag once;
  std::call_once(once, [&cc] {
    cc.LogWarn(
        "flow/vk: LMFLOW_VK_FORCE_STAGING is set — every Image is treated as device-only, so "
        "upload and download go through staging buffers. This is a test-only switch; unset it "
        "for production, where it costs an extra allocation, copy and full sync per frame.");
  });
}

}  // namespace detail

/// 驻留设备的负载(storage buffer)。
///
/// 这是 GPU 段之间流动的 payload 类型。它**不是** LMFlowBuffer —— 端口类型检查会在
/// 建图期拒绝把它接到 CPU 算子上。
///
/// `ready` 是生产者在时间线上签发的值:消费者提交时以它为等待值(设备侧等待,CPU 不阻塞),
/// 只有 Download 才做主机侧等待。
///
/// 移动语义、不可复制 —— 一个 Image 唯一拥有其 buffer/memory。扇出时引擎按引用共享同一
/// payload(只读),不复制。
class Image {
 public:
  Image() = default;

  Image(Image&& other) noexcept { MoveFrom(std::move(other)); }
  Image& operator=(Image&& other) noexcept {
    if (this != &other) {
      Reset();
      MoveFrom(std::move(other));
    }
    return *this;
  }
  Image(const Image&) = delete;
  Image& operator=(const Image&) = delete;
  ~Image() { Reset(); }

  /// 在设备上分配一块 storage buffer。
  ///
  /// 优先 DEVICE_LOCAL;若该类型同时 HOST_VISIBLE(ARM 统一内存/软件实现),上传下载
  /// 就能直接映射而不需要 staging。
  static Image Allocate(const std::shared_ptr<Context>& context, int32_t dtype, int ndim,
                        const int64_t* shape) {
    if (ndim <= 0 || ndim > kMaxNdim) {
      throw std::invalid_argument("flow/vk: Image ndim must be within [1, 4]");
    }
    if (shape == nullptr) throw std::invalid_argument("flow/vk: Image shape must not be null");
    size_t count = 1;
    for (int i = 0; i < ndim; ++i) {
      if (shape[i] <= 0) throw std::invalid_argument("flow/vk: Image shape must be positive");
      count = detail::CheckedMultiply(count, static_cast<size_t>(shape[i]),
                                      "Image element count");
    }
    const size_t byte_count = detail::CheckedMultiply(count, DtypeSize(dtype), "Image byte size");
    static_assert(sizeof(VkDeviceSize) >= sizeof(size_t), "VkDeviceSize must hold size_t");
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(byte_count);

    Image image;
    image.dtype_ = dtype;
    image.ndim_ = ndim;
    for (int i = 0; i < ndim; ++i) image.shape_[i] = shape[i];

    // 计算 buffer 池化:先尝试从池里 best-fit 复用一块空闲 buffer。复用**不改变任何语义**:
    // 内存类型仍由 buffer 实际类型推出(见下),ready_ 归零,下次提交按新时间线值登记。
    // 匹配按「host-visible 与否」:统一内存挑 host-visible 类型,独显挑纯 device-local,
    // 二者不会混池。若池里没有合适的(或从未命中过),走下面的创建路径。
    //
    // 已知的一个小缺口:这里拿 `unified_memory()`(设备属性)当期望值,而实际挑中的类型可能
    // 落到下面第 ④ 档兜底(纯 device-local)。那种 buffer 归还池后 hv 为假、期望值为真,于是
    // 永远匹配不上,白占一个槽位直到被淘汰。只影响命中率不影响正确性 —— 真要修得把期望的
    // host 可见性从「挑类型」那段逻辑里透出来,而不是用设备属性近似。
    Context::BufferSlot slot;
    const bool from_pool = [&] {
      std::lock_guard<std::mutex> guard(context->submit_mutex());
      context->ReclaimCompletedLocked();  // 先回收:把已完成的 buffer 归还池,便于下面复用
      return context->TryAcquireImageLocked(bytes, context->unified_memory(), &slot);
    }();
    if (!from_pool) {
      slot.capacity = bytes;
      auto cleanup = detail::MakeScopeGuard([&] { context->DestroySlot(slot); });
      VkBufferCreateInfo buffer_info{};
      buffer_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
      buffer_info.size = bytes;
      buffer_info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                          VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
      buffer_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
      Check(vkCreateBuffer(context->device(), &buffer_info, nullptr, &slot.buffer),
            "vkCreateBuffer");

      VkMemoryRequirements requirements{};
      vkGetBufferMemoryRequirements(context->device(), slot.buffer, &requirements);
      VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
      // 统一内存上按三档优先级挑,而不是碰运气,也不要求 cached 与 coherent 兼备:
      //
      //   ① cached + coherent —— 最好,零拷贝且无需缓存维护
      //   ② cached,非 coherent —— 仍可零拷贝,但读写要显式 invalidate / flush
      //   ③ 只有 coherent(未缓存)—— 退回拷贝路径
      //
      // ②这一档是必须的:实测 5 种 Mali(G52/G57/G615/G625/G720)**都没有** cached+coherent
      // 的类型,只有 cached 非 coherent 的。若像先前那样要求两者兼备,等于在所有 Mali 上
      // 静默关掉零拷贝下载(分配照样成功、结果照样对,只是白白多一整次回读拷贝)。
      //
      // 显式排序同样必要:18 台真机上未缓存的 HOST_VISIBLE|COHERENT 类型**都排在**缓存版
      // 之前,所以「取第一个匹配」在 memoryTypeBits 放行它时就会选中未缓存的那个。
      uint32_t type_index = Context::kNoMemoryType;
      if (context->unified_memory()) {
        const VkMemoryPropertyFlags visible = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
        const VkMemoryPropertyFlags coherent = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        const VkMemoryPropertyFlags cached = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        type_index = context->FindMemoryTypeOrNone(requirements.memoryTypeBits,
                                                   want | visible | coherent | cached);
        if (type_index == Context::kNoMemoryType) {
          type_index = context->FindMemoryTypeOrNone(requirements.memoryTypeBits,
                                                    want | visible | cached);
        }
        if (type_index == Context::kNoMemoryType) {
          type_index = context->FindMemoryTypeOrNone(requirements.memoryTypeBits,
                                                    want | visible | coherent);
        }
      }
      if (type_index == Context::kNoMemoryType) {
        type_index = context->FindMemoryType(requirements.memoryTypeBits, want);
      }
      VkMemoryAllocateInfo allocate{};
      allocate.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
      allocate.allocationSize = requirements.size;
      allocate.memoryTypeIndex = type_index;
      Check(vkAllocateMemory(context->device(), &allocate, nullptr, &slot.memory),
            "vkAllocateMemory");
      Check(vkBindBufferMemory(context->device(), slot.buffer, slot.memory, 0),
            "vkBindBufferMemory");
      // capacity 记 **buffer 大小**(= bytes),不是 requirements.size。复用门槛按它判断,
      // 否则会把一个更小的 VkBuffer 当成更大的用 —— 详见 Context::BufferSlot 的注释。
      slot.type_index = type_index;
      context->NoteImageAllocation();
      cleanup.Release();
    }
    // 只有分配 + 绑定全部成功后才把资源交给 Image;失败时局部 cleanup 直接销毁,
    // 不会经过 Reset 把未绑定/半成品 buffer 放进可复用池。
    image.buffer_ = slot.buffer;
    image.memory_ = slot.memory;
    image.capacity_ = slot.capacity;
    image.type_index_ = slot.type_index;
    image.context_ = context;
    // 三个标志都由**实际挑中的**内存类型推出,而不是由 unified_memory() 推断 ——
    // 落到第 ④ 档(纯 device-local)时 host_visible 必须是 false。
    const VkMemoryPropertyFlags picked = context->memory_type_flags(image.type_index_);
    image.host_visible_ = (picked & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
    image.host_cached_ = (picked & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != 0;
    image.host_coherent_ = (picked & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    // 测试专用:强制把本 Image 当作 device-only 显存,从而走 staging 上传/回读路径。
    // 底层显存不变(仍是上面挑中的类型),只是不再当它 host-visible。见 ForceStagingForTest。
    if (detail::ForceStagingForTest()) {
      image.host_visible_ = false;
      image.host_cached_ = false;
      image.host_coherent_ = false;
    }
    return image;
  }

  bool valid() const { return buffer_ != VK_NULL_HANDLE; }
  const std::shared_ptr<Context>& context() const { return context_; }
  VkBuffer buffer() const { return buffer_; }
  VkDeviceMemory memory() const { return memory_; }
  bool host_visible() const { return host_visible_; }
  /// 映射出的内存是否既 HOST_CACHED 又 HOST_COHERENT —— 零拷贝下载的前提。
  bool host_cached() const { return host_cached_; }
  /// 映射出的内存是否 HOST_COHERENT。false 时主机读写前后必须显式 invalidate / flush
  /// (Mali 唯一的缓存类型就是非 coherent 的)。
  bool host_coherent() const { return host_coherent_; }
  /// 生产者签发的时间线值;0 表示无需等待。
  uint64_t ready() const { return ready_; }
  void SetReady(uint64_t value) { ready_ = value; }
  int32_t dtype() const { return dtype_; }
  int ndim() const { return ndim_; }
  int64_t shape(int index) const { return shape_[index]; }

  size_t element_count() const {
    size_t count = 1;
    for (int i = 0; i < ndim_; ++i) {
      count = detail::CheckedMultiply(count, static_cast<size_t>(shape_[i]),
                                      "Image element count");
    }
    return count;
  }
  size_t byte_size() const {
    return detail::CheckedMultiply(element_count(), DtypeSize(dtype_), "Image byte size");
  }

  /// 把一次 dispatch 的一次性资源挂到本 Image 上,随它一起延迟回收。
  void RetainDispatch(VkCommandBuffer command_buffer, VkDescriptorSet descriptor_set) {
    command_buffer_ = command_buffer;
    descriptor_set_ = descriptor_set;
  }

 private:
  void Reset() noexcept {
    if (!context_) return;
    try {
      if (buffer_ == VK_NULL_HANDLE) {
        context_.reset();
        return;
      }
      // 不做主机等待:把资源登记到延迟回收表,由后续提交顺带回收。计算 buffer 走
      // RetireImageLocked —— 时间线值过后归还 Image 池复用而非销毁(一次性 command
      // buffer / descriptor set 仍照常销毁)。
      //
      // 登记值必须是**已签发的最大时间线值**,而不是本 Image 自己的 ready_:统一内存路径的
      // Upload 只做主机 memcpy、不提交,ready_ 保持 0,而读它的 dispatch 却可能仍在飞行 ——
      // 若按 ready_=0 登记,ReclaimUpTo 会立刻 vkDestroyBuffer/vkFreeMemory,GPU 便读到已
      // 释放的显存(表现为驱动 worker 线程段错误)。按最大签发值登记才覆盖所有在途引用。
      Context::BufferSlot slot;
      slot.buffer = buffer_;
      slot.memory = memory_;
      slot.capacity = capacity_;
      slot.type_index = type_index_;
      {
        std::lock_guard<std::mutex> guard(context_->submit_mutex());
        context_->RetireImageLocked(context_->last_issued_locked(), command_buffer_,
                                    descriptor_set_, slot);
        context_->ReclaimCompletedLocked();
      }
      buffer_ = VK_NULL_HANDLE;
      memory_ = VK_NULL_HANDLE;
      command_buffer_ = VK_NULL_HANDLE;
      descriptor_set_ = VK_NULL_HANDLE;
      context_.reset();
    } catch (...) {
      // Destructors and noexcept move assignment cannot propagate mutex errors. Leak the
      // handles instead of risking a partially retired image; device teardown reclaims them.
    }
  }

  void MoveFrom(Image&& other) noexcept {
    context_ = std::move(other.context_);
    buffer_ = other.buffer_;
    memory_ = other.memory_;
    command_buffer_ = other.command_buffer_;
    descriptor_set_ = other.descriptor_set_;
    ready_ = other.ready_;
    dtype_ = other.dtype_;
    ndim_ = other.ndim_;
    host_visible_ = other.host_visible_;
    host_cached_ = other.host_cached_;
    host_coherent_ = other.host_coherent_;
    capacity_ = other.capacity_;
    type_index_ = other.type_index_;
    for (int i = 0; i < kMaxNdim; ++i) shape_[i] = other.shape_[i];
    other.buffer_ = VK_NULL_HANDLE;
    other.memory_ = VK_NULL_HANDLE;
    other.command_buffer_ = VK_NULL_HANDLE;
    other.descriptor_set_ = VK_NULL_HANDLE;
    other.capacity_ = 0;
    other.type_index_ = 0;
    other.ndim_ = 0;
  }

  std::shared_ptr<Context> context_;
  VkBuffer buffer_ = VK_NULL_HANDLE;
  VkDeviceMemory memory_ = VK_NULL_HANDLE;
  VkCommandBuffer command_buffer_ = VK_NULL_HANDLE;
  VkDescriptorSet descriptor_set_ = VK_NULL_HANDLE;
  uint64_t ready_ = 0;
  int32_t dtype_ = 0;
  int ndim_ = 0;
  bool host_visible_ = false;
  bool host_cached_ = false;
  bool host_coherent_ = false;
  /// 本 buffer 的创建大小(`VkBufferCreateInfo::size`,即请求字节数 —— **不是**
  /// `requirements.size`)。归还池时按它记录,复用据此匹配;缘由见 Context::BufferSlot。
  VkDeviceSize capacity_ = 0;
  /// 本 buffer 挑中的内存类型(池化复用时据此重推 host 标志)。
  uint32_t type_index_ = 0;
  int64_t shape_[kMaxNdim] = {0, 0, 0, 0};
};

namespace detail {

/// 把主机内存拷进/拷出一块 host-visible 的设备内存。
/// 把主机内存拷进/拷出一块 host-visible 的设备内存。
///
/// `coherent=false` 时(Mali 唯一的缓存类型就是这样)必须按规范显式做缓存维护:写完
/// flush 才能让设备看见,读前 invalidate 才能让主机看见。漏掉就是静默读到/写出陈旧数据。
///
/// 整块映射(VK_WHOLE_SIZE)而非只映射 bytes:这样 VkMappedMemoryRange 用
/// offset=0 + VK_WHOLE_SIZE 一定落在已映射范围内,也就无需理会 nonCoherentAtomSize
/// 的对齐约束。
inline void CopyMapped(const std::shared_ptr<Context>& context, VkDeviceMemory memory,
                       void* host, size_t bytes, bool to_device, bool coherent) {
  void* mapped = nullptr;
  Check(vkMapMemory(context->device(), memory, 0, VK_WHOLE_SIZE, 0, &mapped), "vkMapMemory");
  auto unmap = MakeScopeGuard([&] { vkUnmapMemory(context->device(), memory); });
  VkMappedMemoryRange range{};
  range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
  range.memory = memory;
  range.offset = 0;
  range.size = VK_WHOLE_SIZE;
  if (to_device) {
    std::memcpy(mapped, host, bytes);
    if (!coherent) {
      Check(vkFlushMappedMemoryRanges(context->device(), 1, &range),
            "vkFlushMappedMemoryRanges");
    }
  } else {
    if (!coherent) {
      Check(vkInvalidateMappedMemoryRanges(context->device(), 1, &range),
            "vkInvalidateMappedMemoryRanges");
    }
    std::memcpy(host, mapped, bytes);
  }
}

}  // namespace detail

namespace detail {

/// 零拷贝下载交给引擎的释放状态。
///
/// 输出包**可能比产生它的 Image 活得久**(扇出、下游缓存),所以这里必须连**持有 Image 的
/// 那个输入包**一起留住:它析构才会走 Image::Reset 去按时间线退还显存。unmap 必须先于
/// 那次析构发生,故两件事在同一个回调里按序做。
struct MappedHandoff {
  std::shared_ptr<Context> context;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  Packet owner;
};

/// 引擎在最后一个包引用消失时调用一次;可能落在任意工作线程上。
inline void ReleaseMappedHandoff(void* user_data) {
  auto* state = static_cast<MappedHandoff*>(user_data);
  if (state->context && state->memory != VK_NULL_HANDLE) {
    vkUnmapMemory(state->context->device(), state->memory);
  }
  delete state;  // owner 在此析构 —— 显存随之进入延迟回收表
}

}  // namespace detail

/// 把一个 1~4 维 LMFlowBuffer 上传到设备。
///
/// 统一内存(ARM / 软件实现)直接映射拷贝,**不经 staging**;独显则走 staging buffer
/// 加一次队列拷贝。两种情况都是 CPU→GPU 边界,阻塞在此是预期的。
inline Image Upload(const std::shared_ptr<Context>& context, const LMFlowBuffer& buffer) {
  if (buffer.ndim <= 0 || buffer.ndim > kMaxNdim) {
    throw std::invalid_argument("flow/vk: Upload supports buffers with ndim within [1, 4]");
  }
  if (!BufferIsContiguous(buffer)) {
    throw std::invalid_argument(
        "flow/vk: Upload needs a row-major contiguous buffer, but the descriptor is strided "
        "(a padded cv::Mat row or a sliced numpy view looks like this); pack it first");
  }
  Image image = Image::Allocate(context, buffer.dtype, buffer.ndim, buffer.shape);
  const size_t bytes = image.byte_size();

  if (image.host_visible()) {
    detail::CopyMapped(context, image.memory(), buffer.data, bytes, /*to_device=*/true,
                       image.host_coherent());
    return image;
  }

  // ⚠ 以下 staging 路径的**硬件触发条件**(设备完全没有 host-visible 显存)从未在真机上
  // 出现过;但其**代码逻辑**已可经 `LMFLOW_VK_FORCE_STAGING=1` 在统一内存设备/CI(lavapipe)
  // 上强制执行并逐字节校验(见文件头第 3 点与 detail::ForceStagingForTest)。改动仍请当心:
  // 延迟回收是本 adapter 历史 use-after-free 的高发区。
  //
  // 触发条件是 `host_visible()` 为假,也就是**设备完全没有** DEVICE_LOCAL|HOST_VISIBLE
  // 的内存类型。实测 18 台移动 GPU(Adreno 613/710/722/740/810/812/829/830/840/850 与
  // Mali G52/G57/G615/G625/G720)加 llvmpipe,**全部**存在这样的类型,于是一律走上面的
  // 映射路径。**至于独显则尚未证实**:预期它也不例外(即便没有 Resizable BAR,仍应暴露
  // 那个传统 256 MB 的 PCIe BAR 窗口,故「关掉 ReBAR」造不出这个场景),但手头独显的
  // Vulkan 驱动版本错配、无法枚举,所以这一条是**推断而非实测**。也就是说:目前既没有
  // 已验证的触发实例,也不能断言独显一定不触发。
  //
  // 要验证它,需要一台确实没有该内存类型的设备;`adapters/vulkan/benchmarks` 之外还有个
  // 更直接的办法:把 vkGetPhysicalDeviceMemoryProperties 的输出打出来,看有没有同时带
  // 这两个位的类型。在拿到这样一台设备之前,这段代码保留但**不应被信任**:它含一次内存
  // 分配、一个命令缓冲、一次队列提交和一次延迟回收登记 —— 而本 adapter 历史上的
  // use-after-free 正是出在同一套延迟回收机制里。
  //
  // 对称地,`Download` 也有 staging 回读分支(device→staging→host),故完整 GPU→CPU 回路
  // 在这类设备上同样可用,`VkDownload` 不再有 Open 期门禁。
  //
  // staging buffer -> vkCmdCopyBuffer;提交后 staging **归还池复用**而非销毁(见
  // Context::AcquireStagingLocked / RetireStagingLocked)。此前这条路不可达、无所谓;现在它
  // 在真独显与 FORCE_STAGING 下每帧执行,池化避免每帧 vkCreateBuffer + vkAllocateMemory
  // (后者受 maxMemoryAllocationCount 限制),尺寸稳态时稳态零新分配。
  Context::BufferSlot staging;
  bool staging_acquired = false;
  VkCommandBuffer command_buffer = VK_NULL_HANDLE;
  bool command_allocated = false;
  uint64_t signalled = 0;
  bool submitted = false;
  bool retired = false;
  auto cleanup = detail::MakeScopeGuard([&] {
    if (retired) return;
    std::lock_guard<std::mutex> guard(context->submit_mutex());
    if (submitted) {
      context->RetireStagingLocked(signalled, command_buffer, staging);
    } else {
      if (command_allocated) context->FreeDispatchLocked(command_buffer, VK_NULL_HANDLE);
      if (staging_acquired) context->DestroySlot(staging);
    }
  });
  {
    std::lock_guard<std::mutex> guard(context->submit_mutex());
    context->ReclaimCompletedLocked();  // 先回收:把已完成的 staging 归还池,便于下面复用
    staging = context->AcquireStagingLocked(bytes);
    staging_acquired = true;
  }
  // 锁外写 staging:此刻它已出池、尚未登记回收,是本次调用私有,无并发访问(历史上的
  // use-after-free 正出在「过早登记 + 锁外访问」,这里顺序相反,安全)。
  detail::CopyMapped(context, staging.memory, buffer.data, bytes, /*to_device=*/true,
                     /*coherent=*/true);  // staging 就是按 HOST_COHERENT 分配的

  {
    std::lock_guard<std::mutex> guard(context->submit_mutex());
    context->AllocateCommandLocked(&command_buffer);
    command_allocated = true;
    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    Check(vkBeginCommandBuffer(command_buffer, &begin), "vkBeginCommandBuffer");
    VkBufferCopy region{};
    region.size = bytes;
    vkCmdCopyBuffer(command_buffer, staging.buffer, image.buffer(), 1, &region);
    Check(vkEndCommandBuffer(command_buffer), "vkEndCommandBuffer");
    signalled = context->SubmitLocked(command_buffer, /*wait_value=*/0);
    submitted = true;
    context->RetireStagingLocked(signalled, command_buffer, staging);
    retired = true;
  }
  image.SetReady(signalled);
  return image;
}

/// 把设备负载下载成一个引擎分配的 LMFlowBuffer 包。
///
/// 这是整条链上唯一需要主机等待的地方 —— 先等生产者的时间线值,再读回。两条路:host-visible
/// 显存直接映射读回;device-only 显存(经典独显)经一个 host-visible staging buffer 回读。
inline Packet Download(const Image& image) {
  const std::shared_ptr<Context>& context = image.context();

  int64_t shape[kMaxNdim] = {0, 0, 0, 0};
  for (int i = 0; i < image.ndim(); ++i) shape[i] = image.shape(i);
  // 免初始化分配:回读会把整块写满 —— 输出包按同一 ndim/shape/dtype 分配,其字节数就等于
  // image.byte_size(),而下面的 CopyMapped 正好拷这么多字节,故满足「emit 前写满」的契约。
  // 用保证清零的 new_buffer 等于每帧白做一次全缓冲 memset(24 MB 量级约 0.4 ms 起)。
  LMFlowBuffer out{};
  Packet packet = Packet::NewBufferUninitialized(image.ndim(), shape, image.dtype(), &out);
  if (packet.IsEmpty()) {
    throw std::runtime_error("flow/vk: lmflow_packet_new_buffer_uninit failed");
  }
  const size_t bytes = image.byte_size();

  // host-visible 显存(统一内存/软件实现):等生产者写完,直接映射读回。
  if (image.host_visible()) {
    context->WaitTimeline(image.ready());
    detail::CopyMapped(context, image.memory(), out.data, bytes, /*to_device=*/false,
                       image.host_coherent());
    return packet;
  }

  // device-only 显存(经典独显):没有可映射的地址,经 host-visible staging buffer 回读 ——
  // 即 Upload staging 路径的**镜像+反向**(device image → staging → host)。
  //
  // Vulkan 规范保证每台设备都至少有一个 HOST_VISIBLE|HOST_COHERENT 内存类型,故 staging
  // 分配恒可成立;因此本分支对任何设备都可用,不再需要 Open 期门禁。
  //
  // 生命周期(防 use-after-free):staging buffer/memory 与命令缓冲在**读回之后**才登记进
  // 延迟回收表 —— 在此之前它们不在 retired_ 里,别的线程的 ReclaimCompletedLocked 碰不到,
  // 故锁外读回不会被并发回收提前释放。历史上的 use-after-free 正出在「过早登记 + 锁外访问」。
  // 池化:与 Upload 一样,staging 从池 best-fit 复用、回读完毕后归还池(见
  // Context::AcquireStagingLocked / RetireStagingLocked),避免每帧新建 + vkAllocateMemory。
  Context::BufferSlot staging;
  uint64_t signalled = 0;
  VkCommandBuffer command_buffer = VK_NULL_HANDLE;
  bool staging_acquired = false;
  bool command_allocated = false;
  bool submitted = false;
  bool retired = false;
  auto cleanup = detail::MakeScopeGuard([&] {
    if (retired) return;
    std::lock_guard<std::mutex> guard(context->submit_mutex());
    if (submitted) {
      context->RetireStagingLocked(signalled, command_buffer, staging);
    } else {
      if (command_allocated) context->FreeDispatchLocked(command_buffer, VK_NULL_HANDLE);
      if (staging_acquired) context->DestroySlot(staging);
    }
  });
  {
    std::lock_guard<std::mutex> guard(context->submit_mutex());
    context->ReclaimCompletedLocked();
    staging = context->AcquireStagingLocked(bytes);  // usage 含 TRANSFER_DST,可作拷贝目的
    staging_acquired = true;
    context->AllocateCommandLocked(&command_buffer);
    command_allocated = true;
    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    Check(vkBeginCommandBuffer(command_buffer, &begin), "vkBeginCommandBuffer");
    VkBufferCopy region{};
    region.size = bytes;
    vkCmdCopyBuffer(command_buffer, image.buffer(), staging.buffer, 1, &region);
    Check(vkEndCommandBuffer(command_buffer), "vkEndCommandBuffer");
    // 设备侧等生产者的时间线值:等待目的阶段必须是 TRANSFER(拷贝就发生在这一阶段),
    // 用默认的 COMPUTE_SHADER 会漏掉这次拷贝、读到半成品。见 SubmitLocked。
    signalled = context->SubmitLocked(command_buffer, /*wait_value=*/image.ready(),
                                      VK_PIPELINE_STAGE_TRANSFER_BIT);
    submitted = true;
  }

  // GPU→CPU 边界:等这次回读拷贝完成,再读 staging。staging 已出池、尚未登记回收、且为本
  // 调用私有,故锁外读取安全(与新建时同一不变量:未登记 ⇒ 并发回收碰不到)。
  context->WaitTimeline(signalled);
  detail::CopyMapped(context, staging.memory, out.data, bytes, /*to_device=*/false,
                     /*coherent=*/true);  // staging 按 HOST_COHERENT 分配,无需 invalidate

  // 读完了,现在才把 staging 与命令缓冲交给延迟回收:时间线已过 signalled,下一次
  // ReclaimCompletedLocked 就把 staging **归还池**复用。
  {
    std::lock_guard<std::mutex> guard(context->submit_mutex());
    context->RetireStagingLocked(signalled, command_buffer, staging);
    retired = true;
    context->ReclaimCompletedLocked();
  }
  return packet;
}

/// 零拷贝下载:把已映射的设备内存**直接交给引擎**,不再拷进一个新包。
///
/// 适用条件由 `CanDownloadMapped` 判定,必须先问再调:内存要既 HOST_VISIBLE 又
/// **HOST_CACHED**(ARM 统一内存与软件实现如此)。未缓存/写合并内存 —— 独显的 PCIe BAR
/// 窗口正是这种 —— 绝不能走这条路:下游 CPU 算子的每次访存都会过总线,比一次 bulk
/// memcpy 慢得多,那种设备上 `Download()` 的拷贝反而是对的。
///
/// `image_packet` 是持有 vk::Image 的包,并在此**移交所有权**:引擎会一直持有它,直到
/// 下游放掉最后一个引用,才 unmap 并把显存交还延迟回收表。
///
/// 交出的视图标了 READONLY —— 它是设备内存的视图,扇出时多个下游共享同一份;想就地改写
/// 的下游会照常走 CoW 复制一份,不会写穿到显存上。
inline Packet DownloadMapped(Packet image_packet) {
  const Image* image = image_packet.TryGet<Image>();
  if (!image || !image->valid()) {
    throw std::invalid_argument("flow/vk: DownloadMapped needs a valid vk::Image packet");
  }
  if (!image->host_visible() || !image->host_cached()) {
    throw std::invalid_argument(
        "flow/vk: DownloadMapped needs host-cached, host-coherent device memory; check "
        "CanDownloadMapped() first and fall back to Download()");
  }

  // 先把要用的东西取成值,后面 image_packet 会被移走,不再依赖 image 指针。
  std::shared_ptr<Context> context = image->context();
  const VkDeviceMemory memory = image->memory();
  const int ndim = image->ndim();
  const int32_t dtype = image->dtype();
  const bool coherent = image->host_coherent();
  int64_t shape[kMaxNdim] = {0, 0, 0, 0};
  for (int i = 0; i < ndim; ++i) shape[i] = image->shape(i);

  // 交出去之前必须等生产者写完 —— 之后读的是下游 CPU 算子,引擎不会替我们同步。
  context->WaitTimeline(image->ready());

  // 整块映射,便于下面用 offset=0 + VK_WHOLE_SIZE 做缓存维护(无需管 nonCoherentAtomSize)。
  void* mapped = nullptr;
  Check(vkMapMemory(context->device(), memory, 0, VK_WHOLE_SIZE, 0, &mapped), "vkMapMemory");
  auto unmap = detail::MakeScopeGuard([&] { vkUnmapMemory(context->device(), memory); });
  if (!coherent) {
    // 非 coherent 内存(Mali 唯一的缓存类型)必须先 invalidate,否则主机读到的是陈旧
    // 缓存行。这里只需做一次:GPU 已经写完(上面等过时间线),而交出的视图是 READONLY,
    // 此后不会再有设备侧写入。
    VkMappedMemoryRange range{};
    range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
    range.memory = memory;
    range.offset = 0;
    range.size = VK_WHOLE_SIZE;
    Check(vkInvalidateMappedMemoryRanges(context->device(), 1, &range),
          "vkInvalidateMappedMemoryRanges");
  }

  LMFlowBuffer view{};
  view.data = mapped;
  view.ndim = ndim;
  view.dtype = dtype;
  int64_t stride = static_cast<int64_t>(DtypeSize(dtype));
  for (int i = ndim - 1; i >= 0; --i) {
    view.shape[i] = shape[i];
    view.strides[i] = stride;
    stride *= shape[i];
  }
  view.flags = LMFLOW_BUF_FLAG_READONLY;

  auto* state = new detail::MappedHandoff{context, memory, std::move(image_packet)};
  auto cleanup = detail::MakeScopeGuard([&] {
    vkUnmapMemory(context->device(), memory);
    delete state;
  });
  unmap.Release();  // cleanup 现在负责 unmap + 删除未交接的 state
  Packet adopted = Packet::AdoptBuffer(view, detail::ReleaseMappedHandoff, state);
  if (adopted.IsEmpty()) {
    // 契约:失败时 release_fn 不会被调用,所有权仍归我们,自己收拾干净。
    throw std::runtime_error("flow/vk: lmflow_packet_adopt_buffer rejected the mapped view");
  }
  cleanup.Release();  // 成功后由 ReleaseMappedHandoff 负责 unmap
  return adopted;
}

/// 本 Image 能否走零拷贝下载。见 `DownloadMapped` 的条件说明。
inline bool CanDownloadMapped(const Image& image) {
  return image.valid() && image.host_visible() && image.host_cached();
}

/// 把一个一维 dispatch 入队,产出新的设备负载。
///
/// 生产者的时间线值作为等待值、新值记到输出上 —— **CPU 线程不阻塞**,这就是连续 GPU
/// 段不落主机的机制。`push_constants` 直接透传给 shader 的 push constant 块。
/// 一次 1 输入 1 输出 dispatch 里**因算子而异**的部分。
///
/// 各算子之间真正不同的只有两样:输出的形状/类型,以及工作规模 —— 其余(分配命令缓冲与
/// descriptor set、把 src/dst 写进 binding 0/1、推 push constants、按生产者时间线值提交、
/// 记录同步点与延迟回收)完全一致。把这两样参数化,算子里就不必再抄一遍那四十来行。
///
/// 全部留空即"输出与输入同形同类型、按输出元素数铺 1 维",也就是 `EnqueueUnary` 的行为。
///
/// `global` 是**要覆盖的工作项数**,不是工作组数 —— 组数由本函数按 `local_size` 向上取整,
/// 免得每个算子各自做一遍除法(算错就是覆盖不全或越界)。`local_size` 必须与 shader 里
/// `layout(local_size_...)` 声明的一致。
struct DispatchSpec {
  int32_t dtype = 0;                      ///< 0 = 沿用输入的 dtype
  int ndim = 0;                           ///< 0 = 沿用输入的 ndim/shape
  const int64_t* shape = nullptr;         ///< ndim 非 0 时必填
  /// 0 = 按输出元素数铺 1 维;[1,3] = 只使用前 work_dim 个维度。
  int work_dim = 0;
  uint32_t global[3] = {0, 0, 0};         ///< 要覆盖的工作项数
  /// 有效维度(work_dim 为 0 时为 1 维)必须 > 0,且与 shader 的 local_size 一致。
  uint32_t local_size[3] = {64, 1, 1};    ///< 须与 shader 的 local_size 一致
};

namespace detail {

/// 默认 1 维 dispatch 的工作项数。Vulkan 的 group count 是 uint32_t,因此输出元素数
/// 也必须能放进 uint32_t;这里在分配输出前用宽整数检查乘积与上界。
inline uint64_t DefaultDispatchOutputElements(const int64_t* shape, int ndim) {
  uint64_t elements = 1;
  for (int i = 0; i < ndim; ++i) {
    if (shape[i] <= 0) {
      throw std::invalid_argument("flow/vk: dispatch output dimensions must be positive");
    }
    const uint64_t dim = static_cast<uint64_t>(shape[i]);
    if (dim > UINT32_MAX || elements > UINT32_MAX / dim) {
      throw std::invalid_argument("flow/vk: dispatch output element count exceeds UINT32_MAX");
    }
    elements *= dim;
  }
  return elements;
}

struct DispatchPlan {
  uint32_t groups[3] = {1, 1, 1};
};

/// 在分配输出与编译 shader 之前验证 dispatch,并用 uint64_t 计算工作组数,避免
/// `global + local - 1` 与 `static_cast<uint32_t>(output.element_count())` 的溢出。
inline DispatchPlan PlanDispatch(const DispatchSpec& spec, uint64_t output_elements,
                                 const VkPhysicalDeviceLimits& limits) {
  if (spec.work_dim < 0 || spec.work_dim > 3) {
    throw std::invalid_argument("flow/vk: DispatchSpec.work_dim must be within [0, 3]");
  }
  if (spec.work_dim == 0 &&
      (output_elements == 0 || output_elements > UINT32_MAX)) {
    throw std::invalid_argument(
        "flow/vk: default dispatch output element count must be within [1, UINT32_MAX]");
  }
  const int work_dim = spec.work_dim == 0 ? 1 : spec.work_dim;
  DispatchPlan plan;
  uint64_t invocations = 1;
  for (int i = 0; i < 3; ++i) {
    uint32_t global = 1;
    uint32_t local = 1;
    if (i < work_dim) {
      global = spec.work_dim == 0 && i == 0 ? static_cast<uint32_t>(output_elements)
                                           : spec.global[i];
      local = spec.local_size[i];
      if (global == 0 || local == 0) {
        throw std::invalid_argument(
            "flow/vk: active DispatchSpec.global/local_size entries must be positive");
      }
    }
    if (local > limits.maxComputeWorkGroupSize[i]) {
      throw std::invalid_argument("flow/vk: local_size exceeds maxComputeWorkGroupSize");
    }
    if (invocations > limits.maxComputeWorkGroupInvocations / local) {
      throw std::invalid_argument(
          "flow/vk: local_size product exceeds maxComputeWorkGroupInvocations");
    }
    invocations *= local;
    const uint64_t groups = (static_cast<uint64_t>(global) + local - 1) / local;
    if (groups > limits.maxComputeWorkGroupCount[i]) {
      throw std::invalid_argument("flow/vk: group count exceeds maxComputeWorkGroupCount");
    }
    plan.groups[i] = static_cast<uint32_t>(groups);
  }
  return plan;
}

}  // namespace detail

/// 把一个 compute dispatch 入队,产出新的设备负载。
///
/// 生产者的时间线值作为等待值、新值记到输出上 —— **CPU 线程不阻塞**,这就是连续 GPU 段
/// 不落主机的机制。`push_constants` 直接透传给 shader 的 push constant 块。
///
/// 只覆盖「1 输入 1 输出」:`ProgramFor` 建的 descriptor layout 固定是两个 storage buffer,
/// 多输入算子需要另建 layout,不适用本函数。
inline Image Enqueue(const Image& input, const DispatchSpec& spec, const uint32_t* spirv,
                     size_t spirv_words, const std::string& entry, const void* push_constants,
                     uint32_t push_constant_bytes) {
  const std::shared_ptr<Context>& context = input.context();
  int64_t shape[kMaxNdim] = {0, 0, 0, 0};
  const int out_ndim = spec.ndim != 0 ? spec.ndim : input.ndim();
  if (spec.ndim != 0) {
    if (spec.shape == nullptr) {
      throw std::invalid_argument("flow/vk: DispatchSpec.ndim set but shape is null");
    }
    if (spec.ndim < 0 || spec.ndim > kMaxNdim) {
      throw std::invalid_argument("flow/vk: DispatchSpec.ndim must be within [1, 4]");
    }
    for (int i = 0; i < spec.ndim; ++i) shape[i] = spec.shape[i];
  } else {
    for (int i = 0; i < input.ndim(); ++i) shape[i] = input.shape(i);
  }
  const uint64_t output_elements =
      spec.work_dim == 0 ? detail::DefaultDispatchOutputElements(shape, out_ndim) : 0;
  const detail::DispatchPlan plan =
      detail::PlanDispatch(spec, output_elements, context->compute_limits());
  Image output =
      Image::Allocate(context, spec.dtype != 0 ? spec.dtype : input.dtype(), out_ndim, shape);

  const Context::Program& program =
      context->ProgramFor(spirv, spirv_words, entry, push_constant_bytes);

  uint64_t signalled = 0;
  VkCommandBuffer command_buffer = VK_NULL_HANDLE;
  VkDescriptorSet descriptor_set = VK_NULL_HANDLE;
  {
    std::lock_guard<std::mutex> guard(context->submit_mutex());
    context->ReclaimCompletedLocked();
    context->AllocateLocked(program.set_layout, &command_buffer, &descriptor_set);
    auto dispatch_cleanup = detail::MakeScopeGuard([&] {
      context->FreeDispatchLocked(command_buffer, descriptor_set);
    });

    VkDescriptorBufferInfo buffers[2]{};
    buffers[0].buffer = input.buffer();
    buffers[0].range = VK_WHOLE_SIZE;
    buffers[1].buffer = output.buffer();
    buffers[1].range = VK_WHOLE_SIZE;
    VkWriteDescriptorSet writes[2]{};
    for (uint32_t i = 0; i < 2; ++i) {
      writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      writes[i].dstSet = descriptor_set;
      writes[i].dstBinding = i;
      writes[i].descriptorCount = 1;
      writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
      writes[i].pBufferInfo = &buffers[i];
    }
    vkUpdateDescriptorSets(context->device(), 2, writes, 0, nullptr);

    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    Check(vkBeginCommandBuffer(command_buffer, &begin), "vkBeginCommandBuffer");
    vkCmdBindPipeline(command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE, program.pipeline);
    vkCmdBindDescriptorSets(command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE,
                            program.pipeline_layout, 0, 1, &descriptor_set, 0, nullptr);
    if (push_constant_bytes) {
      vkCmdPushConstants(command_buffer, program.pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                         push_constant_bytes, push_constants);
    }
    vkCmdDispatch(command_buffer, plan.groups[0], plan.groups[1], plan.groups[2]);
    Check(vkEndCommandBuffer(command_buffer), "vkEndCommandBuffer");

    signalled = context->SubmitLocked(command_buffer, input.ready());
    output.SetReady(signalled);
    output.RetainDispatch(command_buffer, descriptor_set);
    dispatch_cleanup.Release();
  }
  return output;
}

/// `Enqueue` 的薄封装:输出与输入同形同类型,按元素数铺 1 维。
inline Image EnqueueUnary(const Image& input, const uint32_t* spirv, size_t spirv_words,
                          const std::string& entry, const void* push_constants,
                          uint32_t push_constant_bytes, uint32_t local_size_x = 64) {
  DispatchSpec spec;
  spec.local_size[0] = local_size_x;
  return Enqueue(input, spec, spirv, spirv_words, entry, push_constants, push_constant_bytes);
}

/// LMFlowBuffer -> Image。
///
/// 随 adapter 的 kernels archive 以 **"VkUpload"** 注册(见 kernels/bridge.cc),所以链
/// `lmflow::vulkan_kernels` 的宿主图里直接写 `kernel: VkUpload` 即可,不必自己注册。
/// 只链 `lmflow::vulkan`(纯管道)的宿主仍需自行注册,名字随意。
///
/// ⚠ 若你想用**自己的**上传算子,请换一个注册名:重名时 `LMFLOW_REGISTER_KERNEL_AS`
/// 不检查返回值,两次注册会静默丢掉一个,谁生效取决于静态初始化顺序。
class UploadKernel : public Kernel {
 public:
  static void GetContract(Contract& c) {
    c.InputSetBuiltin(0, LMFLOW_TYPE_BUFFER);
    c.OutputSet<Image>(0);
  }

  /// 只做一件事:强制 staging 开着时留个声。**不做任何门禁** —— 任何设备都能上传。
  Status Open(lmflow::Context& cc) override {
    detail::WarnIfForcedStaging(cc);
    return Status::Ok();
  }

  Status Process(lmflow::Context& cc) override {
    Packet input = cc.TakeInput(0);
    LMFlowBuffer buffer{};
    if (!input.AsBuffer(&buffer)) return cc.Fail("VkUpload expects an LMFlowBuffer input");
    cc.Emit(0, Packet::Make<Image>(Upload(Context::Shared(), buffer)));
    return Status::Ok();
  }
};

/// Image -> LMFlowBuffer。
///
/// 随 adapter 的 kernels archive 以 **"VkDownload"** 注册(见 kernels/bridge.cc);重名
/// 注意事项同 `UploadKernel`。
class DownloadKernel : public Kernel {
 public:
  static void GetContract(Contract& c) {
    c.InputSet<Image>(0);
    c.OutputSetBuiltin(0, LMFLOW_TYPE_BUFFER);
  }

  // 任何设备都能下载,故**没有** Open 期门禁:host-visible 显存直接映射回读,device-only
  // 显存(经典独显)走 staging 回读(见 Download)。早先「device-only 无回读路径 → Open
  // 失败」的分支已随 staging 回读落地而移除。下面这个 Open 只负责告警,不拒绝任何设备。
  Status Open(lmflow::Context& cc) override {
    detail::WarnIfForcedStaging(cc);
    return Status::Ok();
  }

  Status Process(lmflow::Context& cc) override {
    Packet input = cc.TakeInput(0);
    const Image* image = input.TryGet<Image>();
    if (!image || !image->valid()) return cc.Fail("VkDownload expects a vk::Image input");
    // 主机缓存的统一内存上,把映射直接交给引擎,省掉整次回读拷贝;其余设备照常拷。
    if (CanDownloadMapped(*image)) {
      cc.Emit(0, DownloadMapped(std::move(input)));
    } else {
      cc.Emit(0, Download(*image));
    }
    return Status::Ok();
  }
};

}  // namespace vk
}  // namespace lmflow

LMFLOW_DECLARE_TYPE_NAME(lmflow::vk::Image, "lmflow.vulkan.Image")

#endif  // LMFLOW_VULKAN_HPP_
