/*
 * Copyright (C) 2026 youfa <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef SDK_ANDROID_SRC_JNI_JAVA_HTTP_PROVIDER_JNI_H_
#define SDK_ANDROID_SRC_JNI_JAVA_HTTP_PROVIDER_JNI_H_

#include <jni.h>
#include <memory>
#include <string>
#include <unordered_map>

#include "base/net/http/http_provider.h"
#include "third_party/jni_zero/java_refs.h"

namespace ave {
namespace jni {

using ave::base::net::HTTPConnection;
using ave::base::net::HTTPProvider;

class JavaHttpConnection : public HTTPConnection {
 public:
  JavaHttpConnection(JNIEnv* env,
                     const jni_zero::JavaRef<jobject>& j_connection);
  ~JavaHttpConnection() override = default;

  bool Connect(
      const char* uri,
      const std::unordered_map<std::string, std::string>& headers) override;
  void Disconnect() override;
  ssize_t ReadAt(off64_t offset, void* data, size_t size) override;
  off64_t GetSize() override;
  status_t GetMIMEType(std::string& mime_type) override;
  status_t GetUri(std::string& uri) override;

 private:
  jni_zero::ScopedJavaGlobalRef<jobject> j_connection_;
};

class JavaHttpProvider : public HTTPProvider {
 public:
  JavaHttpProvider(JNIEnv* env, const jni_zero::JavaRef<jobject>& j_provider);
  ~JavaHttpProvider() override = default;

  std::shared_ptr<HTTPConnection> CreateConnection() override;
  bool SupportsScheme(const std::string& scheme) override;

 private:
  jni_zero::ScopedJavaGlobalRef<jobject> j_provider_;
};

}  // namespace jni
}  // namespace ave

#endif  // SDK_ANDROID_SRC_JNI_JAVA_HTTP_PROVIDER_JNI_H_
