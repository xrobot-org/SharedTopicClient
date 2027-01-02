# SharedTopicClient

多 Topic 数据打包与 UART 转发模块 / Module that packs multi-Topic data and forwards it over a UART

## 1. 模块作用 / Purpose

SharedTopicClient 订阅多个 Topic，把每次发布打包后通过 UART 发送，对端用 `SharedTopic` 解析并发布到对端的 domain。

- 构造时，SharedTopicClient 在给定 domain 中查找每个 Topic 并注册 Topic 回调。Topic 须在构造 SharedTopicClient 之前创建，例如发布它的模块在配置中排在 SharedTopicClient 之前；未找到的 Topic 输出错误日志 `Topic not found`，随后进入 LibXR 的致命错误处理（Debug 与 Release 构建相同）。UART 须有可写的 `write_port_`，且打包后的最大长度（载荷长度 + `Topic::PACK_BASE_SIZE`）不超过 `write_port_` 的容量。
- 发送由 Topic 回调和写完成回调驱动。所有 Topic 共用 `slot_count` 个固定的数据包槽位，每个槽位的字节数取订阅 Topic 中最大的打包后长度。槽位由一个 `SlotPool` 管理：认领到的槽位在槽内原地打包，发布后由发送端按发布顺序取出，发送完再释放。发送推进由 `LibXR::SerializedService` 串行化，任意上下文同一时刻只有一个推进者。
- Topic 发布时，回调认领一个空槽位，用 `Topic::PackRaw()` 把载荷和消息时间戳打包进槽，发布该槽，然后请求发送。认领不到空槽位时丢弃这条新数据，该背压由所有 Topic 共用。
- 每次发送推进都会持续把已发布的槽位交给 UART 的 `WritePort`，数据拷入写队列后立即归还槽位，直到槽池为空或 `WritePort` 暂时忙/满。`WritePort` 忙或写队列满时保留当前未接纳的槽位，由之后的写完成回调或 Topic 回调按原发布顺序继续重试；其他写入错误会丢弃该数据包并归还槽位。`WritePort` 的忙闲与容量决定一次写入是否被接收，`in_isr` 取取得发送推进权的那次调用的上下文。

SharedTopicClient subscribes to several Topics, packs every publication and sends it over a UART; the peer parses the stream with `SharedTopic` and publishes it in its own domain.

- Upon construction, SharedTopicClient looks up every Topic in its domain and registers a Topic callback on it. The Topics must be created before SharedTopicClient is constructed, for example by Modules placed before SharedTopicClient in the configuration; a Topic that is not found is logged as the error `Topic not found` and then enters the LibXR fatal error handler (the same in debug and release builds). The UART must have a writable write port, and the largest packed size (payload + `Topic::PACK_BASE_SIZE`) must fit into the write port capacity.
- Transmission is driven by the Topic callbacks and the write-done callback. All Topics share `slot_count` fixed packet slots, each sized for the largest packed subscribed Topic. One `SlotPool` owns those slots: a claimed slot is packed in place, published, taken by the sender in publish order and released after the write. TX progress is serialized by `LibXR::SerializedService`, so exactly one context advances it at a time.
- On each publication the callback claims a free slot, packs the payload and the message timestamp into it with `Topic::PackRaw()`, publishes the slot and requests TX. If no slot is free the new packet is dropped; this back-pressure is shared by all Topics.
- Each TX service pass keeps handing published slots to the UART `WritePort` and returning each slot as soon as its bytes are copied into the write queue, until either the pool is empty or the `WritePort` is busy or full. When the `WritePort` is busy or full, that unaccepted slot is retained so the next write-done callback or Topic callback retries it in order; other write errors drop that packet and return its slot. The `WritePort` decides from its own busy state and capacity whether a write is accepted, and `in_isr` is the context of the call that holds TX progress.

## 2. 时间戳 / Timestamp

转发时保留 LibXR 消息的时间戳：本地回调收到 `(timestamp, payload)`，`Topic::PackRaw(payload, buffer, timestamp)` 把时间戳写入串口数据包，对端 `SharedTopic` 解析后以同一时间戳发布。因此需要同步的 Topic，其载荷不必另带时间戳字段。

The LibXR message timestamp is preserved: the local callback receives `(timestamp, payload)`, `Topic::PackRaw(payload, buffer, timestamp)` writes it into the packet, and the peer `SharedTopic` publishes with the same timestamp. Payloads of synchronized Topics therefore carry no timestamp field of their own.

## 3. 构造接口 / Constructor

```cpp
SharedTopicClient(LibXR::UART& uart,
                  uint32_t slot_count = 16,
                  std::initializer_list<TopicConfig> topic_configs = {"topic1", {"topic2", "libxr_def_domain"}});
```

依赖：

- `uart`：发送数据包的 `LibXR::UART`。

配置参数：

- `slot_count`：共享的待发槽位数量，大于 0，默认 16。
- `topic_configs`：需要订阅并转发的 Topic 列表，至少一项。每项是 Topic 名（domain 为 `libxr_def_domain`），或 `{topic, domain}`。默认值列出两个 Topic，`topic1` 与 `topic2`，均在 domain `libxr_def_domain` 中。被转发的 Topic 须在本实例构造前创建，创建它们的模块实例在 `modules:` 中排在本实例之前，或由 BSP 创建。

Dependencies:

- `uart`: the `LibXR::UART` the packets are sent on.

Configuration parameters:

- `slot_count`: number of shared pending slots, greater than 0, default 16.
- `topic_configs`: list of Topics to subscribe to and forward, at least one item. Each item is a Topic name (domain `libxr_def_domain`) or `{topic, domain}`. The default lists two Topics, `topic1` and `topic2`, both in the domain `libxr_def_domain`. The forwarded Topics must be created before this instance is constructed: the instances that create them are listed before this one in `modules:`, or they are created by the BSP.

## 4. Topic

| Topic | 方向 | 类型 | 说明 |
| --- | --- | --- | --- |
| `topic_configs` 中的每个 Topic（默认 `topic1`、`topic2`） | 订阅 | 该 Topic 创建时的类型 | 每次发布被打包并通过 UART 发送 |

| Topic | Direction | Type | Meaning |
| --- | --- | --- | --- |
| Each Topic of `topic_configs` (default `topic1`, `topic2`) | Subscribe | the type the Topic was created with | Every publication is packed and sent over the UART |

## 5. 配置示例 / Configuration Example

`xrobot instance add xrobot-org/SharedTopicClient` 写入的实例，`uart` 填写为 BSP 通过 `XR_REGISTER`（硬件注册）注册的 UART 名称，`topic_configs` 填写为需要转发的 Topic：

An instance written by `xrobot instance add xrobot-org/SharedTopicClient`, with `uart` set to a UART name registered by the BSP with `XR_REGISTER` (Registration) and `topic_configs` set to the Topics to forward:

```yaml
modules:
  - module: xrobot-org/SharedTopicClient
    id: shared_topic_client
    args:
      - uart: usb_otg_hs_cdc
      - slot_count: 16
      - topic_configs: '{"ahrs_quaternion"}'
```

## 6. 依赖与硬件 / Dependencies and Hardware

依赖：LibXR。

硬件：一个与接收端相连、`write_port_` 可写的 UART。

Dependencies: LibXR.

Hardware: one UART with a writable write port, connected to the receiver.
