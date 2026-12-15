#include <drogon/nosql/KafkaConsumer.h>
#include <drogon/nosql/KafkaProducer.h>
#include <ultrantor/utils/Logger.h>

namespace drogon
{
namespace nosql
{
std::shared_ptr<KafkaProducer> KafkaProducer::newKafkaProducer(
    const KafkaProducerConfig &)
{
    LOG_FATAL << "Kafka is not supported by drogon, please install the "
                 "librdkafka library (librdkafka-dev) first.";
    abort();
}

void KafkaProducer::flushAsync(KafkaFlushCallback callback)
{
    // Skipped build: the factory above aborts, so no KafkaProducerImpl
    // exists to provide the shared-ownership bounded flush. KafkaProducer
    // has no enable_shared_from_this, so submitting a task capturing raw
    // this could outlive the producer. Report -1 (could not be queued),
    // the documented flushAsync failure result, instead.
    if (callback)
    {
        callback(-1);
    }
}

std::shared_ptr<KafkaConsumer> KafkaConsumer::newKafkaConsumer(
    const KafkaConsumerConfig &,
    ultrantor::EventLoop *)
{
    LOG_FATAL << "Kafka is not supported by drogon, please install the "
                 "librdkafka library (librdkafka-dev) first.";
    abort();
}
}
}
