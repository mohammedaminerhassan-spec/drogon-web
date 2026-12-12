#include <drogon/nosql/KafkaConsumer.h>
#include <drogon/nosql/KafkaProducer.h>
#include <trantor/utils/Logger.h>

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

std::shared_ptr<KafkaConsumer> KafkaConsumer::newKafkaConsumer(
    const KafkaConsumerConfig &,
    trantor::EventLoop *)
{
    LOG_FATAL << "Kafka is not supported by drogon, please install the "
                 "librdkafka library (librdkafka-dev) first.";
    abort();
}
}
}
