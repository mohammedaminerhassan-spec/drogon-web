#pragma once

// Umbrella header for drogon-web: one include pulls in the whole stack.
//
// Ownership boundary:
//  * ultrantor (networking/) owns networking: transport, HTTP/1.1 wire
//    server/client, WebSocket framing, TLS policy and crypto primitives.
//  * drogon owns the framework on top of it: controllers/filters/plugins,
//    sessions, config, ORM, NoSQL/SQL clients and the app extensions
//    (AI/MCP/GraphQL/media/S3/notify/...).
//
// Applications and benchmarks should only need this header (plus linking
// the drogon target); drogon's HTTP binding layer translates between the
// ultrantor wire views/writers and drogon's request/response objects.

#include <ultrantor/exports.h>
#include <ultrantor/net/EventLoop.h>
#include <ultrantor/net/EventLoopThread.h>
#include <ultrantor/net/EventLoopThreadPool.h>
#include <ultrantor/net/InetAddress.h>
#include <ultrantor/net/TcpServer.h>
#include <ultrantor/net/TcpClient.h>
#include <ultrantor/net/TcpConnection.h>
#include <ultrantor/net/AsyncStream.h>
#include <ultrantor/net/Resolver.h>
#include <ultrantor/net/Channel.h>
#include <ultrantor/net/Certificate.h>
#include <ultrantor/net/TLSPolicy.h>
#include <ultrantor/net/callbacks.h>
#include <ultrantor/http2/Http2Server.h>
#include <ultrantor/http2/Http2Client.h>
#include <ultrantor/http3/Http3Server.h>
#include <ultrantor/http3/Http3Client.h>
#include <ultrantor/http/HttpClient.h>
#include <ultrantor/http/HttpParser.h>
#include <ultrantor/http/HttpServer.h>
#include <ultrantor/http/PicoScan.h>
#include <ultrantor/http/RadixRouter.h>
#include <ultrantor/websocket/WebSocketCodec.h>
#include <ultrantor/websocket/WebSocketSession.h>
#include <ultrantor/utils/Date.h>
#include <ultrantor/utils/Logger.h>
#include <ultrantor/utils/AsyncFileLogger.h>
#include <ultrantor/utils/BoundedWorkerPool.h>
#include <ultrantor/utils/ConcurrentTaskQueue.h>
#include <ultrantor/utils/Funcs.h>
#include <ultrantor/utils/LockFreeQueue.h>
#include <ultrantor/utils/LogStream.h>
#include <ultrantor/utils/MsgBuffer.h>
#include <ultrantor/utils/NonCopyable.h>
#include <ultrantor/utils/NumaArena.h>
#include <ultrantor/utils/ObjectPool.h>
#include <ultrantor/utils/SerialTaskQueue.h>
#include <ultrantor/utils/SlabAllocator.h>
#include <ultrantor/utils/TaskQueue.h>
#include <ultrantor/utils/TemporaryBuffer.h>
#include <ultrantor/utils/ThreadAffinity.h>
#include <ultrantor/utils/TimingWheel.h>
#include <ultrantor/utils/Utilities.h>

#include <drogon/CacheMap.h>
#include <drogon/HttpAppFramework.h>
#include <drogon/JsonValue.h>
#include <drogon/HttpClient.h>
#include <drogon/HttpController.h>
#include <drogon/HttpSimpleController.h>
#include <drogon/utils/Utilities.h>
#include <drogon/MultiPart.h>
#include <drogon/plugins/Plugin.h>
#include <drogon/plugins/SecureSSLRedirector.h>
#include <drogon/plugins/AccessLogger.h>
#include <drogon/plugins/RealIpResolver.h>
#include <drogon/plugins/Hodor.h>
#include <drogon/plugins/SlashRemover.h>
#include <drogon/plugins/GlobalFilters.h>
#include <drogon/plugins/PromExporter.h>
#include <drogon/plugins/HealthCheck.h>
#include <drogon/plugins/Tracing.h>
#include <drogon/plugins/Cors.h>
#include <drogon/plugins/SecurityHeaders.h>
#include <drogon/plugins/HeaderPropagator.h>
#include <drogon/plugins/ExceptionHandler.h>
#include <drogon/plugins/OtlpExporter.h>
#include <drogon/plugins/Alerting.h>
#include <drogon/plugins/ErrorInjection.h>
#include <drogon/plugins/CongestionControl.h>
#include <drogon/IntranetIpFilter.h>
#include <drogon/LocalHostFilter.h>
#include <drogon/Cookie.h>
#include <drogon/Session.h>
#include <drogon/IOThreadStorage.h>
#include <drogon/UploadFile.h>
#include <drogon/orm/DbClient.h>

#include <drogon/Attribute.h>
#include <drogon/DrClassMap.h>
#include <drogon/DrObject.h>
#include <drogon/DrTemplate.h>
#include <drogon/DrTemplateBase.h>
#include <drogon/DynamicConfig.h>
#include <drogon/HttpBinder.h>
#include <drogon/HttpFilter.h>
#include <drogon/HttpMiddleware.h>
#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/HttpTypes.h>
#include <drogon/HttpViewData.h>
#include <drogon/NotFound.h>
#include <drogon/PubSubService.h>
#include <drogon/RateLimiter.h>
#include <drogon/RequestStream.h>
#include <drogon/Sse.h>
#include <drogon/Transport.h>
#include <drogon/WebSocketClient.h>
#include <drogon/WebSocketConnection.h>
#include <drogon/WebSocketController.h>
#include <drogon/drogon_callbacks.h>
#include <drogon/drogon_test.h>

// drogon utilities
#include <drogon/utils/Arena.h>
#include <drogon/utils/AsyncFile.h>
#include <drogon/utils/BlockingDetector.h>
#include <drogon/utils/CircuitBreaker.h>
#include <drogon/utils/Clock.h>
#include <drogon/utils/Deadline.h>
#include <drogon/utils/DistLock.h>
#include <drogon/utils/FunctionTraits.h>
#include <drogon/utils/HttpConstraint.h>
#include <drogon/utils/JsonBinding.h>
#include <drogon/utils/JsonSerialize.h>
#include <drogon/utils/LruCache.h>
#include <drogon/utils/OpenApiGenerator.h>
#include <drogon/utils/OStringStream.h>
#include <drogon/utils/PasswordHash.h>
#include <drogon/utils/PeriodicTask.h>
#include <drogon/utils/RcuVariable.h>
#include <drogon/utils/Resilience.h>
#include <drogon/utils/SchemaValidator.h>
#include <drogon/utils/coroutine.h>
#include <drogon/utils/monitoring.h>
#include <drogon/utils/monitoring/Collector.h>
#include <drogon/utils/monitoring/Counter.h>
#include <drogon/utils/monitoring/Gauge.h>
#include <drogon/utils/monitoring/Histogram.h>
#include <drogon/utils/monitoring/Metric.h>
#include <drogon/utils/monitoring/Registry.h>
#include <drogon/utils/monitoring/Sample.h>
#include <drogon/utils/monitoring/StopWatch.h>

// drogon plugins (remaining)
#include <drogon/plugins/CsrfFilter.h>
#include <drogon/plugins/DevTools.h>
#include <drogon/plugins/IdempotencyFilter.h>
#include <drogon/plugins/JwtAuth.h>
#include <drogon/plugins/RbacFilter.h>
#include <drogon/plugins/Redirector.h>
#include <drogon/plugins/SqlTimingHook.h>
#include <drogon/plugins/WasmPlugin.h>

// drogon security (app-level auth/session helpers; wire crypto/TLS lives
// in ultrantor)
#include <drogon/security/Abac.h>
#include <drogon/security/ApiKey.h>
#include <drogon/security/ConstantTime.h>
#include <drogon/security/Crypto.h>
#include <drogon/security/Jwt.h>
#include <drogon/security/Mtls.h>
#include <drogon/security/MultiTenancy.h>
#include <drogon/security/Oidc.h>
#include <drogon/security/Saml.h>
#include <drogon/security/SecureString.h>
#include <drogon/security/SsrfGuard.h>
#include <drogon/security/TenantFilter.h>
#include <drogon/security/WebAuthn.h>

// drogon extensions
#include <drogon/ai/LlmGateway.h>
#include <drogon/discovery/Discovery.h>
#include <drogon/graphql/GraphQL.h>
#include <drogon/jobs/JobQueue.h>
#include <drogon/mcp/McpClient.h>
#include <drogon/mcp/McpProcessTransport.h>
#include <drogon/mcp/McpServer.h>
#include <drogon/media/DashManifest.h>
#include <drogon/media/HlsSegmenter.h>
#include <drogon/media/LiveStreamEngine.h>
#include <drogon/media/MediaHttpHandler.h>
#include <drogon/media/MediaIngest.h>
#include <drogon/media/MediaRingBuffer.h>
#include <drogon/media/RtpIngest.h>
#include <drogon/notify/ApnsNotifier.h>
#include <drogon/notify/FcmNotifier.h>
#include <drogon/notify/NotificationBus.h>
#include <drogon/notify/SmsWebhookNotifier.h>
#include <drogon/notify/StripeWebhook.h>
#include <drogon/notify/WebhookNotifier.h>
#include <drogon/s3/AzureBlobClient.h>
#include <drogon/s3/GcsClient.h>
#include <drogon/s3/S3Client.h>
#include <drogon/s3/SigV4Signer.h>
#include <drogon/smtp/SmtpClient.h>
#include <drogon/wasm/WasmRuntime.h>

// ORM (drogon-owned data layer)
#include <drogon/orm/ArrayParser.h>
#include <drogon/orm/BaseBuilder.h>
#include <drogon/orm/CoroMapper.h>
#include <drogon/orm/Criteria.h>
#include <drogon/orm/DbConfig.h>
#include <drogon/orm/DbListener.h>
#include <drogon/orm/DbRouting.h>
#include <drogon/orm/DbTypes.h>
#include <drogon/orm/DeadlineQuery.h>
#include <drogon/orm/Exception.h>
#include <drogon/orm/Field.h>
#include <drogon/orm/FilterBuilder.h>
#include <drogon/orm/FunctionTraits.h>
#include <drogon/orm/Mapper.h>
#include <drogon/orm/Migrations.h>
#include <drogon/orm/PgVector.h>
#include <drogon/orm/QueryBuilder.h>
#include <drogon/orm/QueryCache.h>
#include <drogon/orm/QueryDeadline.h>
#include <drogon/orm/RestfulController.h>
#include <drogon/orm/Result.h>
#include <drogon/orm/ResultIterator.h>
#include <drogon/orm/Row.h>
#include <drogon/orm/RowIterator.h>
#include <drogon/orm/SqlBinder.h>
#include <drogon/orm/TransformBuilder.h>

// NoSQL clients (drogon-owned data layer)
#include <drogon/nosql/RedisClient.h>
#include <drogon/nosql/RedisClusterClient.h>
#include <drogon/nosql/RedisException.h>
#include <drogon/nosql/RedisResult.h>
#include <drogon/nosql/RedisSentinelClient.h>
#include <drogon/nosql/RedisSubscriber.h>
#include <drogon/nosql/MongoClient.h>
#include <drogon/nosql/MongoException.h>
#include <drogon/nosql/MongoResult.h>
#include <drogon/nosql/KafkaConsumer.h>
#include <drogon/nosql/KafkaException.h>
#include <drogon/nosql/KafkaProducer.h>
#include <drogon/nosql/KafkaResult.h>
#include <drogon/nosql/RabbitConsumer.h>
#include <drogon/nosql/RabbitException.h>
#include <drogon/nosql/RabbitProducer.h>
#include <drogon/nosql/RabbitResult.h>
#include <drogon/nosql/ClickHouseClient.h>
#include <drogon/nosql/ClickHouseException.h>
#include <drogon/nosql/ClickHouseResult.h>
#include <drogon/nosql/ElasticsearchClient.h>
#include <drogon/nosql/ElasticsearchException.h>
#include <drogon/nosql/ElasticsearchResult.h>
#include <drogon/nosql/MeilisearchClient.h>
#include <drogon/nosql/MeilisearchException.h>
#include <drogon/nosql/MeilisearchResult.h>
#include <drogon/nosql/QdrantClient.h>
#include <drogon/nosql/QdrantException.h>
#include <drogon/nosql/QdrantResult.h>
#include <drogon/nosql/MilvusClient.h>
#include <drogon/nosql/MilvusException.h>
#include <drogon/nosql/MilvusResult.h>

// gRPC (drogon-owned RPC binding; needs protobuf headers)
#if defined(__has_include)
#if __has_include(<google/protobuf/message_lite.h>)
#include <drogon/grpc/GrpcClient.h>
#include <drogon/grpc/GrpcException.h>
#include <drogon/grpc/GrpcResult.h>
#include <drogon/grpc/GrpcServer.h>
#endif
#endif
