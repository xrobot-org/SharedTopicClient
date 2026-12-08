#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <mutex>
#include <thread>
#include <vector>

#include "SharedTopicClient.hpp"
#include "libxr.hpp"

namespace
{

void CheckImpl(bool cond, const char* expr, int line)
{
  if (!cond)
  {
    std::fprintf(stderr, "CHECK FAILED at line %d: %s\n", line, expr);
    std::abort();
  }
}

#define CHECK(cond) CheckImpl((cond), #cond, __LINE__)

struct TestPayload
{
  uint32_t source = 0U;
  uint32_t seq = 0U;
  uint64_t check = 0U;
};

constexpr uint64_t ComputeTag(uint32_t source, uint32_t seq)
{
  return (static_cast<uint64_t>(source) << 32) ^
         (static_cast<uint64_t>(seq) * 0x9E3779B97F4A7C15ULL + 0x517CC1B727220A95ULL);
}

class FakeUart : public LibXR::UART
{
 public:
  FakeUart(size_t write_queue_slots, size_t write_buffer_size)
      : LibXR::UART(&read_port_, &write_port_),
        read_port_(64U),
        write_port_(write_queue_slots, write_buffer_size)
  {
    active_instance_.store(this, std::memory_order_release);
    write_port_ = &FakeUart::OnWriteStatic;
  }

  ~FakeUart()
  {
    FakeUart* expected = this;
    (void)active_instance_.compare_exchange_strong(expected, nullptr,
                                                   std::memory_order_acq_rel);
  }

  LibXR::ErrorCode SetConfig(Configuration, bool) override
  {
    return LibXR::ErrorCode::OK;
  }

  LibXR::WritePort* GetWritePort() { return &write_port_; }

  void SetSyncDrain(bool enabled)
  {
    sync_drain_.store(enabled, std::memory_order_release);
  }

  void SetOnWriteHook(std::function<void(bool in_isr)> hook)
  {
    on_write_hook_ = std::move(hook);
  }

  /// 从唯一消费上下文按上限排空 WritePort（不可嵌套进入消费作用域）
  /// Drain up to max_packets from the sole consumer context (scopes must not nest)
  size_t Drain(bool drain_in_isr, size_t max_packets = std::numeric_limits<size_t>::max())
  {
    bool expected = false;
    if (!draining_.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
    {
      return 0U;
    }

    size_t drained = 0U;
    while (drained < max_packets)
    {
      std::vector<uint8_t> packet;
      {
        auto wq = write_port_.GetWriteQueue(drain_in_isr);
        if (wq.Empty())
        {
          break;
        }
        const size_t n = wq.AvailableSize();
        packet.resize(n);
        wq.PopAll(packet.data());
        // 离开作用域触发 ~WriteQueue() -> 同步回调 OnWriteDone -> KickTx
        // Leaving scope runs ~WriteQueue() -> inline OnWriteDone -> KickTx
      }
      {
        std::lock_guard<std::mutex> lock(rx_mutex_);
        stream_bytes_.insert(stream_bytes_.end(), packet.begin(), packet.end());
      }
      if (active_write_depth_.load(std::memory_order_acquire) > 0U)
      {
        inline_drain_count_.fetch_add(1U, std::memory_order_release);
      }
      ++drained;
    }

    draining_.store(false, std::memory_order_release);
    return drained;
  }

  size_t DrainOne(bool drain_in_isr) { return Drain(drain_in_isr, 1U); }

  std::vector<uint8_t> TakeStreamBytes()
  {
    std::lock_guard<std::mutex> lock(rx_mutex_);
    std::vector<uint8_t> out;
    out.swap(stream_bytes_);
    return out;
  }

  bool InWriteNotify() const
  {
    return active_write_depth_.load(std::memory_order_acquire) > 0U;
  }

  uint32_t NotifyCount() const { return notify_count_.load(std::memory_order_acquire); }

  uint32_t InlineDrainCount() const
  {
    return inline_drain_count_.load(std::memory_order_acquire);
  }

  uint32_t MaxWriteDepth() const
  {
    return max_write_depth_.load(std::memory_order_acquire);
  }

  uint32_t NormalNotifyCount() const
  {
    return normal_notify_count_.load(std::memory_order_acquire);
  }

  uint32_t IsrNotifyCount() const
  {
    return isr_notify_count_.load(std::memory_order_acquire);
  }

 private:
  static void OnWriteStatic(LibXR::WritePort& port, bool in_isr)
  {
    FakeUart* self = active_instance_.load(std::memory_order_acquire);
    CHECK(self != nullptr && &self->write_port_ == &port);
    self->HandleWrite(in_isr);
  }

  void HandleWrite(bool in_isr)
  {
    const uint32_t depth =
        active_write_depth_.fetch_add(1U, std::memory_order_acq_rel) + 1U;
    uint32_t prev_max = max_write_depth_.load(std::memory_order_relaxed);
    while (depth > prev_max && !max_write_depth_.compare_exchange_weak(
                                   prev_max, depth, std::memory_order_relaxed))
    {
    }

    notify_count_.fetch_add(1U, std::memory_order_release);
    if (in_isr)
    {
      isr_notify_count_.fetch_add(1U, std::memory_order_release);
    }
    else
    {
      normal_notify_count_.fetch_add(1U, std::memory_order_release);
    }

    if (sync_drain_.load(std::memory_order_acquire))
    {
      (void)Drain(in_isr);
    }

    if (on_write_hook_)
    {
      auto hook = std::move(on_write_hook_);
      on_write_hook_ = nullptr;
      hook(in_isr);
    }

    active_write_depth_.fetch_sub(1U, std::memory_order_acq_rel);
  }

  static inline std::atomic<FakeUart*> active_instance_{nullptr};

  LibXR::ReadPort read_port_;
  LibXR::WritePort write_port_;
  std::atomic<bool> sync_drain_{false};
  std::atomic<bool> draining_{false};
  std::atomic<uint32_t> notify_count_{0U};
  std::atomic<uint32_t> inline_drain_count_{0U};
  std::atomic<uint32_t> normal_notify_count_{0U};
  std::atomic<uint32_t> isr_notify_count_{0U};
  std::atomic<uint32_t> active_write_depth_{0U};
  std::atomic<uint32_t> max_write_depth_{0U};
  std::function<void(bool)> on_write_hook_;
  std::mutex rx_mutex_;
  std::vector<uint8_t> stream_bytes_;
};

std::vector<TestPayload> DecodePackets(LibXR::Topic::Server& server,
                                       LibXR::Topic::TopicHandle topic,
                                       const std::vector<uint8_t>& bytes)
{
  std::vector<TestPayload> received;
  auto cb = LibXR::Topic::Callback::Create(
      [](bool, std::vector<TestPayload>* out, LibXR::MicrosecondTimestamp,
         TestPayload& payload) { out->push_back(payload); },
      &received);
  LibXR::Topic view(topic);
  view.RegisterCallback(cb);

  if (!bytes.empty())
  {
    const size_t parsed =
        server.ParseData(LibXR::ConstRawData{bytes.data(), bytes.size()});
    CHECK(parsed == received.size());
  }
  return received;
}

/// 1) 没有空槽：ServiceTx 持槽期间另一 Topic 爆发 4 次发布占满并超出 2 槽共享池，
///    断言实际入队仅 2 次（3 次因无空槽被拒绝）、静默丢弃且恢复后全部槽位可复用
/// 1) No free slot: burst 4 publications on a second Topic while ServiceTx holds slot 0;
///    assert only 2 writes enqueue (3 dropped for lack of free slots) and full recovery
void TestNoFreeSlot()
{
  constexpr size_t PACK_SIZE = sizeof(TestPayload) + LibXR::Topic::PACK_BASE_SIZE;
  auto domain = LibXR::Topic::Domain("stc_no_free_slot_dom");
  auto topic_a = LibXR::Topic::CreateTopic<TestPayload>("stc_no_free_a", &domain);
  auto topic_b = LibXR::Topic::CreateTopic<TestPayload>("stc_no_free_b", &domain);

  static FakeUart* uart = new FakeUart(16U, PACK_SIZE * 16U);
  uart->SetSyncDrain(false);

  static SharedTopicClient* client =
      new SharedTopicClient(*uart, 2U,
                            {{"stc_no_free_a", "stc_no_free_slot_dom"},
                             {"stc_no_free_b", "stc_no_free_slot_dom"}});

  // topic_a 占住 1 个槽位在 ServiceTx -> Write 中尚未 Release；此时 topic_b 连发 4 条，
  // 第 1 条抢到剩余 1 个共享槽位，后 3 条因 slots_.Acquire() != OK 被安全丢弃。
  bool triggered = false;
  uart->SetOnWriteHook(
      [&](bool)
      {
        triggered = true;
        for (uint32_t seq = 1U; seq <= 4U; ++seq)
        {
          TestPayload extra{2U, seq, ComputeTag(2U, seq)};
          topic_b.Publish(extra);
        }
      });

  TestPayload first{1U, 0U, ComputeTag(1U, 0U)};
  topic_a.Publish(first);
  CHECK(triggered);
  // 共发布 5 条，恰有 2 条成功入队写端口、3 条因无空槽被直接拒绝
  CHECK(uart->NotifyCount() == 2U);

  (void)uart->Drain(false);

  auto parse_domain = LibXR::Topic::Domain("stc_no_free_parse_dom");
  auto parse_a = LibXR::Topic::CreateTopic<TestPayload>("stc_no_free_a", &parse_domain);
  auto parse_b = LibXR::Topic::CreateTopic<TestPayload>("stc_no_free_b", &parse_domain);
  std::vector<TestPayload> got_a;
  std::vector<TestPayload> got_b;
  auto cb_a = LibXR::Topic::Callback::Create(
      [](bool, std::vector<TestPayload>* out, LibXR::MicrosecondTimestamp,
         TestPayload& payload) { out->push_back(payload); },
      &got_a);
  auto cb_b = LibXR::Topic::Callback::Create(
      [](bool, std::vector<TestPayload>* out, LibXR::MicrosecondTimestamp,
         TestPayload& payload) { out->push_back(payload); },
      &got_b);
  parse_a.RegisterCallback(cb_a);
  parse_b.RegisterCallback(cb_b);

  LibXR::Topic::Server parser(PACK_SIZE * 4U);
  parser.Register(parse_a);
  parser.Register(parse_b);
  const auto bytes1 = uart->TakeStreamBytes();
  CHECK(parser.ParseData(LibXR::ConstRawData{bytes1.data(), bytes1.size()}) == 2U);
  CHECK(got_a.size() == 1U && got_a[0].seq == 0U && got_a[0].check == ComputeTag(1U, 0U));
  CHECK(got_b.size() == 1U && got_b[0].seq == 1U && got_b[0].check == ComputeTag(2U, 1U));

  // 槽池应全部归还：再次发送 a/b 各 1 条占满 2 槽，应全部送达
  TestPayload next_a{1U, 10U, ComputeTag(1U, 10U)};
  TestPayload next_b{2U, 11U, ComputeTag(2U, 11U)};
  topic_a.Publish(next_a);
  topic_b.Publish(next_b);
  CHECK(uart->NotifyCount() == 4U);
  (void)uart->Drain(false);
  const auto bytes2 = uart->TakeStreamBytes();
  CHECK(parser.ParseData(LibXR::ConstRawData{bytes2.data(), bytes2.size()}) == 2U);
  CHECK(got_a.size() == 2U && got_a[1].seq == 10U);
  CHECK(got_b.size() == 2U && got_b[1].seq == 11U);
  (void)client;
}

/// 2) 写端口写满：WritePort 仅能容纳 1 包且暂停消费时，显式验证写端口返回
/// FULL、后续包不入
///    WritePort 且不泄漏槽位
/// 2) WritePort full: explicitly verify ErrorCode::FULL on full WritePort, zero extra
///    writes admitted, and full slot recovery after drain resumes
void TestWritePortFull()
{
  constexpr size_t PACK_SIZE = sizeof(TestPayload) + LibXR::Topic::PACK_BASE_SIZE;
  auto domain = LibXR::Topic::Domain("stc_wp_full_dom");
  auto pub_topic = LibXR::Topic::CreateTopic<TestPayload>("stc_wp_full_pub", &domain);

  // SPSCQueue<uint8_t>(N) 最多可存 N - 1 字节；+1 保证恰好容纳 1 包而容不下 2 包
  static FakeUart* uart = new FakeUart(1U, PACK_SIZE + 1U);
  uart->SetSyncDrain(false);

  static SharedTopicClient* client =
      new SharedTopicClient(*uart, 4U, {{"stc_wp_full_pub", "stc_wp_full_dom"}});

  TestPayload first{2U, 0U, ComputeTag(2U, 0U)};
  pub_topic.Publish(first);
  CHECK(uart->NotifyCount() == 1U);
  CHECK(uart->GetWritePort()->Size() == PACK_SIZE);

  // 直接探测与 SharedTopicClient 相同的 WritePort 写入路径，确认确实处于 ErrorCode::FULL
  {
    uint8_t probe_buf[PACK_SIZE]{};
    auto noop_cb = LibXR::Callback<LibXR::ErrorCode>::Create(
        [](bool, void*, LibXR::ErrorCode) {}, static_cast<void*>(nullptr));
    LibXR::WriteOperation probe_op(noop_cb);
    CHECK((*uart->GetWritePort())(LibXR::ConstRawData{probe_buf, PACK_SIZE}, probe_op,
                                  false) == LibXR::ErrorCode::FULL);
    CHECK(uart->NotifyCount() == 1U);
  }

  for (uint32_t seq = 1U; seq < 6U; ++seq)
  {
    TestPayload msg{2U, seq, ComputeTag(2U, seq)};
    pub_topic.Publish(msg);
  }
  CHECK(uart->NotifyCount() == 1U);

  CHECK(uart->Drain(false) == 1U);

  auto parse_domain = LibXR::Topic::Domain("stc_wp_full_parse_dom");
  auto parse_topic =
      LibXR::Topic::CreateTopic<TestPayload>("stc_wp_full_pub", &parse_domain);
  LibXR::Topic::Server parser(PACK_SIZE * 4U);
  parser.Register(parse_topic);
  const auto decoded1 = DecodePackets(parser, parse_topic, uart->TakeStreamBytes());
  CHECK(decoded1.size() == 1U);
  CHECK(decoded1[0].seq == 0U && decoded1[0].check == ComputeTag(2U, 0U));

  // 恢复消费并占满 4 个槽位：必须全部恢复发送、无槽位卡死或泄漏
  uart->SetSyncDrain(true);
  for (uint32_t seq = 20U; seq < 24U; ++seq)
  {
    TestPayload msg{2U, seq, ComputeTag(2U, seq)};
    pub_topic.Publish(msg);
  }
  CHECK(uart->NotifyCount() == 5U);
  const auto decoded2 = DecodePackets(parser, parse_topic, uart->TakeStreamBytes());
  CHECK(decoded2.size() == 4U);
  for (uint32_t i = 0U; i < 4U; ++i)
  {
    CHECK(decoded2[i].seq == 20U + i && decoded2[i].check == ComputeTag(2U, 20U + i));
  }
  (void)client;
}

/// 3) 中断与线程同时发布：宿主机多线程分别模拟线程 (in_isr=false) 与中断 (in_isr=true)
///    并发发布，单一消费线程并发排空
///    WritePort（真实硬件中断屏蔽/抢占须在目标平台另行实机验证）
/// 3) Concurrent simulated ISR (in_isr=true) and thread (in_isr=false) publications with
///    one concurrent consumer draining WritePort
void TestConcurrentIsrAndThread()
{
  constexpr size_t PACK_SIZE = sizeof(TestPayload) + LibXR::Topic::PACK_BASE_SIZE;
  constexpr uint32_t MSGS_PER_PRODUCER = 200U;

  auto domain = LibXR::Topic::Domain("stc_conc_dom");
  auto thread_topic = LibXR::Topic::CreateTopic<TestPayload>("stc_conc_thr", &domain);
  auto isr_topic = LibXR::Topic::CreateTopic<TestPayload>("stc_conc_isr", &domain);

  static FakeUart* uart = new FakeUart(32U, PACK_SIZE * 32U);
  uart->SetSyncDrain(false);

  static SharedTopicClient* client = new SharedTopicClient(
      *uart, 8U, {{"stc_conc_thr", "stc_conc_dom"}, {"stc_conc_isr", "stc_conc_dom"}});

  std::atomic<bool> start{false};
  std::atomic<bool> done_producers{false};

  std::thread consumer(
      [&]()
      {
        bool toggle_isr = false;
        while (!done_producers.load(std::memory_order_acquire))
        {
          (void)uart->Drain(toggle_isr);
          toggle_isr = !toggle_isr;
          std::this_thread::yield();
        }
        (void)uart->Drain(false);
        (void)uart->Drain(true);
      });

  std::thread thr_pub(
      [&]()
      {
        while (!start.load(std::memory_order_acquire))
        {
          std::this_thread::yield();
        }
        for (uint32_t seq = 0U; seq < MSGS_PER_PRODUCER; ++seq)
        {
          TestPayload msg{10U, seq, ComputeTag(10U, seq)};
          thread_topic.Publish(msg);
          if ((seq % 4U) == 0U)
          {
            std::this_thread::yield();
          }
        }
      });

  std::thread isr_pub(
      [&]()
      {
        while (!start.load(std::memory_order_acquire))
        {
          std::this_thread::yield();
        }
        for (uint32_t seq = 0U; seq < MSGS_PER_PRODUCER; ++seq)
        {
          TestPayload msg{20U, seq, ComputeTag(20U, seq)};
          isr_topic.PublishFromCallback(msg, true);
          if ((seq % 3U) == 0U)
          {
            std::this_thread::yield();
          }
        }
      });

  start.store(true, std::memory_order_release);
  thr_pub.join();
  isr_pub.join();
  done_producers.store(true, std::memory_order_release);
  consumer.join();

  CHECK(uart->NormalNotifyCount() > 0U);
  CHECK(uart->IsrNotifyCount() > 0U);

  auto parse_domain = LibXR::Topic::Domain("stc_conc_parse_dom");
  auto parse_thr = LibXR::Topic::CreateTopic<TestPayload>("stc_conc_thr", &parse_domain);
  auto parse_isr = LibXR::Topic::CreateTopic<TestPayload>("stc_conc_isr", &parse_domain);

  std::vector<TestPayload> got_thr;
  std::vector<TestPayload> got_isr;
  auto cb_thr = LibXR::Topic::Callback::Create(
      [](bool, std::vector<TestPayload>* out, LibXR::MicrosecondTimestamp,
         TestPayload& payload) { out->push_back(payload); },
      &got_thr);
  auto cb_isr = LibXR::Topic::Callback::Create(
      [](bool, std::vector<TestPayload>* out, LibXR::MicrosecondTimestamp,
         TestPayload& payload) { out->push_back(payload); },
      &got_isr);
  parse_thr.RegisterCallback(cb_thr);
  parse_isr.RegisterCallback(cb_isr);

  LibXR::Topic::Server parser(PACK_SIZE * 4U);
  parser.Register(parse_thr);
  parser.Register(parse_isr);
  const auto bytes = uart->TakeStreamBytes();
  const size_t parsed = parser.ParseData(LibXR::ConstRawData{bytes.data(), bytes.size()});
  CHECK(parsed == got_thr.size() + got_isr.size());
  // 强制断言两个生产方均有实际有效包到达且无撕裂，防止单侧静默全丢仍通过
  CHECK(got_thr.size() >= 20U && got_thr.size() <= MSGS_PER_PRODUCER);
  CHECK(got_isr.size() >= 20U && got_isr.size() <= MSGS_PER_PRODUCER);

  for (size_t i = 0U; i < got_thr.size(); ++i)
  {
    CHECK(got_thr[i].source == 10U && got_thr[i].seq < MSGS_PER_PRODUCER);
    CHECK(got_thr[i].check == ComputeTag(10U, got_thr[i].seq));
    if (i > 0U)
    {
      CHECK(got_thr[i].seq > got_thr[i - 1U].seq);
    }
  }
  for (size_t i = 0U; i < got_isr.size(); ++i)
  {
    CHECK(got_isr[i].source == 20U && got_isr[i].seq < MSGS_PER_PRODUCER);
    CHECK(got_isr[i].check == ComputeTag(20U, got_isr[i].seq));
    if (i > 0U)
    {
      CHECK(got_isr[i].seq > got_isr[i - 1U].seq);
    }
  }

  // 并发压测结束后所有 8 个槽位必须均可立即复用
  uart->SetSyncDrain(true);
  for (uint32_t i = 0U; i < 8U; ++i)
  {
    TestPayload check_msg{30U, 1000U + i, ComputeTag(30U, 1000U + i)};
    thread_topic.Publish(check_msg);
  }
  const auto tail_bytes = uart->TakeStreamBytes();
  const size_t before_tail = got_thr.size();
  CHECK(parser.ParseData(LibXR::ConstRawData{tail_bytes.data(), tail_bytes.size()}) ==
        8U);
  CHECK(got_thr.size() == before_tail + 8U);
  for (size_t i = 0U; i < 8U; ++i)
  {
    CHECK(got_thr[before_tail + i].seq == 1000U + i);
  }
  (void)client;
}

/// 4) 写完成同步重入（持有者内重入 + 退出后无持有者推进）：
///    4a/4b 验证 ~WriteQueue()->OnWriteDone->KickTx 确定发生在 uart_->Write() 返回之前且
///    SerializedService 不嵌套递归；4c 验证 ServiceTx 退出后，外部触发 OnWriteDone
///    接管执行 权并把积压包继续推进完成。
/// 4) Synchronous write-completion reentrancy (holder-inline and post-exit takeover):
///    verify ~WriteQueue()->OnWriteDone->KickTx completes before Write() returns without
///    recursion, and verify post-exit OnWriteDone reclaims execution to flush backlog.
void TestSyncWriteCompletionReentrancy()
{
  constexpr size_t PACK_SIZE = sizeof(TestPayload) + LibXR::Topic::PACK_BASE_SIZE;
  constexpr uint32_t ROUNDS = 32U;

  auto domain = LibXR::Topic::Domain("stc_sync_reent_dom");
  auto thr_a = LibXR::Topic::CreateTopic<TestPayload>("stc_reent_thr_a", &domain);
  auto thr_b = LibXR::Topic::CreateTopic<TestPayload>("stc_reent_thr_b", &domain);
  auto isr_a = LibXR::Topic::CreateTopic<TestPayload>("stc_reent_isr_a", &domain);
  auto isr_b = LibXR::Topic::CreateTopic<TestPayload>("stc_reent_isr_b", &domain);

  static FakeUart* uart = new FakeUart(8U, PACK_SIZE * 8U);
  uart->SetSyncDrain(true);

  static SharedTopicClient* client =
      new SharedTopicClient(*uart, 8U,
                            {{"stc_reent_thr_a", "stc_sync_reent_dom"},
                             {"stc_reent_thr_b", "stc_sync_reent_dom"},
                             {"stc_reent_isr_a", "stc_sync_reent_dom"},
                             {"stc_reent_isr_b", "stc_sync_reent_dom"}});

  // 4a) 线程上下文：证明 Write() 返回前 WritePort 已被排空 (~WriteQueue()->OnWriteDone
  // 已完成)
  for (uint32_t i = 0U; i < ROUNDS; ++i)
  {
    const uint32_t prev_inline = uart->InlineDrainCount();
    uart->SetOnWriteHook(
        [&, i, prev_inline](bool cb_in_isr)
        {
          CHECK(!cb_in_isr);
          CHECK(uart->InWriteNotify());
          CHECK(uart->InlineDrainCount() == prev_inline + 1U);
          CHECK(uart->GetWritePort()->Size() == 0U);
          TestPayload b{11U, i, ComputeTag(11U, i)};
          thr_b.Publish(b);
        });
    TestPayload a{10U, i, ComputeTag(10U, i)};
    thr_a.Publish(a);
  }
  CHECK(uart->MaxWriteDepth() == 1U);
  CHECK(uart->NormalNotifyCount() == ROUNDS * 2U);
  CHECK(uart->InlineDrainCount() == ROUNDS * 2U);
  CHECK(uart->IsrNotifyCount() == 0U);

  auto parse_domain = LibXR::Topic::Domain("stc_sync_reent_parse_dom");
  auto p_thr_a = LibXR::Topic::CreateTopic<TestPayload>("stc_reent_thr_a", &parse_domain);
  auto p_thr_b = LibXR::Topic::CreateTopic<TestPayload>("stc_reent_thr_b", &parse_domain);
  auto p_isr_a = LibXR::Topic::CreateTopic<TestPayload>("stc_reent_isr_a", &parse_domain);
  auto p_isr_b = LibXR::Topic::CreateTopic<TestPayload>("stc_reent_isr_b", &parse_domain);

  std::vector<TestPayload> got_thr_a;
  std::vector<TestPayload> got_thr_b;
  std::vector<TestPayload> got_isr_a;
  std::vector<TestPayload> got_isr_b;
  auto reg = [](LibXR::Topic& tp, std::vector<TestPayload>& dst)
  {
    auto cb = LibXR::Topic::Callback::Create(
        [](bool, std::vector<TestPayload>* out, LibXR::MicrosecondTimestamp,
           TestPayload& payload) { out->push_back(payload); },
        &dst);
    tp.RegisterCallback(cb);
  };
  reg(p_thr_a, got_thr_a);
  reg(p_thr_b, got_thr_b);
  reg(p_isr_a, got_isr_a);
  reg(p_isr_b, got_isr_b);

  LibXR::Topic::Server parser(PACK_SIZE * 4U);
  parser.Register(p_thr_a);
  parser.Register(p_thr_b);
  parser.Register(p_isr_a);
  parser.Register(p_isr_b);

  const auto thr_bytes = uart->TakeStreamBytes();
  CHECK(parser.ParseData(LibXR::ConstRawData{thr_bytes.data(), thr_bytes.size()}) ==
        ROUNDS * 2U);
  CHECK(got_thr_a.size() == ROUNDS && got_thr_b.size() == ROUNDS);
  for (uint32_t i = 0U; i < ROUNDS; ++i)
  {
    CHECK(got_thr_a[i].seq == i && got_thr_a[i].check == ComputeTag(10U, i));
    CHECK(got_thr_b[i].seq == i && got_thr_b[i].check == ComputeTag(11U, i));
  }

  // 4b) ISR 上下文：同上，验证 in_isr == true 与同步完成重入时序
  for (uint32_t i = 0U; i < ROUNDS; ++i)
  {
    const uint32_t prev_inline = uart->InlineDrainCount();
    uart->SetOnWriteHook(
        [&, i, prev_inline](bool cb_in_isr)
        {
          CHECK(cb_in_isr);
          CHECK(uart->InWriteNotify());
          CHECK(uart->InlineDrainCount() == prev_inline + 1U);
          CHECK(uart->GetWritePort()->Size() == 0U);
          TestPayload b{21U, i, ComputeTag(21U, i)};
          isr_b.PublishFromCallback(b, true);
        });
    TestPayload a{20U, i, ComputeTag(20U, i)};
    isr_a.PublishFromCallback(a, true);
  }
  CHECK(uart->MaxWriteDepth() == 1U);
  CHECK(uart->IsrNotifyCount() == ROUNDS * 2U);
  CHECK(uart->InlineDrainCount() == ROUNDS * 4U);

  const auto isr_bytes = uart->TakeStreamBytes();
  CHECK(parser.ParseData(LibXR::ConstRawData{isr_bytes.data(), isr_bytes.size()}) ==
        ROUNDS * 2U);
  CHECK(got_isr_a.size() == ROUNDS && got_isr_b.size() == ROUNDS);
  for (uint32_t i = 0U; i < ROUNDS; ++i)
  {
    CHECK(got_isr_a[i].seq == i && got_isr_a[i].check == ComputeTag(20U, i));
    CHECK(got_isr_b[i].seq == i && got_isr_b[i].check == ComputeTag(21U, i));
  }
  (void)client;
}

/// 4c) 无持有者时的完成回调推进：ServiceTx 在合并事件后退出并留下一条积压包在槽池内，
///     外部消费排空触发 OnWriteDone -> KickTx 重新取得执行权并推走积压包
void TestAsyncWriteDoneWakesBacklog()
{
  constexpr size_t PACK_SIZE = sizeof(TestPayload) + LibXR::Topic::PACK_BASE_SIZE;
  auto domain = LibXR::Topic::Domain("stc_wake_backlog_dom");
  auto tp_a = LibXR::Topic::CreateTopic<TestPayload>("stc_wake_a", &domain);
  auto tp_b = LibXR::Topic::CreateTopic<TestPayload>("stc_wake_b", &domain);
  auto tp_c = LibXR::Topic::CreateTopic<TestPayload>("stc_wake_c", &domain);

  static FakeUart* uart = new FakeUart(8U, PACK_SIZE * 8U);
  uart->SetSyncDrain(false);

  static SharedTopicClient* client =
      new SharedTopicClient(*uart, 4U,
                            {{"stc_wake_a", "stc_wake_backlog_dom"},
                             {"stc_wake_b", "stc_wake_backlog_dom"},
                             {"stc_wake_c", "stc_wake_backlog_dom"}});

  // tp_a 进入 Write 期间连发 tp_b、tp_c；两次 KickTx 合并成一个事件位，ServiceTx 只取走
  // tp_a 与 tp_b 后释放执行权，留下 tp_c 积压在 slots_ 中等待后续 OnWriteDone 唤醒。
  uart->SetOnWriteHook(
      [&](bool)
      {
        TestPayload b{2U, 101U, ComputeTag(2U, 101U)};
        TestPayload c{3U, 102U, ComputeTag(3U, 102U)};
        tp_b.Publish(b);
        tp_c.Publish(c);
      });

  TestPayload a{1U, 100U, ComputeTag(1U, 100U)};
  tp_a.Publish(a);
  CHECK(uart->NotifyCount() == 2U);

  // 排空 tp_a：~WriteQueue() 触发 OnWriteDone(true, OK) -> KickTx(true)，此时
  // SerializedService 无持有者，由 OnWriteDone 接管并把 tp_c 写入 WritePort。
  CHECK(uart->DrainOne(true) == 1U);
  CHECK(uart->NotifyCount() == 3U);
  CHECK(uart->IsrNotifyCount() == 1U);
  CHECK(uart->Drain(true) == 2U);

  auto parse_domain = LibXR::Topic::Domain("stc_wake_backlog_parse_dom");
  auto pa = LibXR::Topic::CreateTopic<TestPayload>("stc_wake_a", &parse_domain);
  auto pb = LibXR::Topic::CreateTopic<TestPayload>("stc_wake_b", &parse_domain);
  auto pc = LibXR::Topic::CreateTopic<TestPayload>("stc_wake_c", &parse_domain);
  std::vector<TestPayload> got_a;
  std::vector<TestPayload> got_b;
  std::vector<TestPayload> got_c;
  auto reg = [](LibXR::Topic& tp, std::vector<TestPayload>& dst)
  {
    auto cb = LibXR::Topic::Callback::Create(
        [](bool, std::vector<TestPayload>* out, LibXR::MicrosecondTimestamp,
           TestPayload& payload) { out->push_back(payload); },
        &dst);
    tp.RegisterCallback(cb);
  };
  reg(pa, got_a);
  reg(pb, got_b);
  reg(pc, got_c);

  LibXR::Topic::Server parser(PACK_SIZE * 4U);
  parser.Register(pa);
  parser.Register(pb);
  parser.Register(pc);
  const auto bytes = uart->TakeStreamBytes();
  CHECK(parser.ParseData(LibXR::ConstRawData{bytes.data(), bytes.size()}) == 3U);
  CHECK(got_a.size() == 1U && got_a[0].seq == 100U &&
        got_a[0].check == ComputeTag(1U, 100U));
  CHECK(got_b.size() == 1U && got_b[0].seq == 101U &&
        got_b[0].check == ComputeTag(2U, 101U));
  CHECK(got_c.size() == 1U && got_c[0].seq == 102U &&
        got_c[0].check == ComputeTag(3U, 102U));
  (void)client;
}

}  // namespace

int main()
{
  LibXR::PlatformInit();
  TestNoFreeSlot();
  TestWritePortFull();
  TestConcurrentIsrAndThread();
  TestSyncWriteCompletionReentrancy();
  TestAsyncWriteDoneWakesBacklog();
  std::printf("ALL_SHARED_TOPIC_CLIENT_TESTS_PASS=1\n");
  return 0;
}
