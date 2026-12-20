#include <drogon/nosql/RabbitConsumer.h>
#include <drogon/nosql/RabbitProducer.h>
#include <ultrantor/utils/Logger.h>

namespace drogon
{
namespace nosql
{
std::shared_ptr<RabbitProducer> RabbitProducer::newRabbitProducer(
    const RabbitProducerConfig &)
{
    LOG_FATAL << "RabbitMQ is not supported by drogon, please install "
                 "the librabbitmq library (librabbitmq-dev) first.";
    abort();
}

std::shared_ptr<RabbitConsumer> RabbitConsumer::newRabbitConsumer(
    const RabbitConsumerConfig &,
    ultrantor::EventLoop *)
{
    LOG_FATAL << "RabbitMQ is not supported by drogon, please install "
                 "the librabbitmq library (librabbitmq-dev) first.";
    abort();
}
}
}
