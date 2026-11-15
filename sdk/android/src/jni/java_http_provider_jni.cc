/*
 * Copyright (C) 2026 youfa <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "java_http_provider_jni.h"

#include <algorithm>
#include <limits>
#include <string>
#include <vector>

#include "base/android/jni/jni_string.h"
#include "base/android/jni/jvm.h"
#include "base/logging.h"
#include "jni_headers/avp/sdk/android/generated_avp_jni/HttpConnection_jni.h"
#include "jni_headers/avp/sdk/android/generated_avp_jni/HttpProvider_jni.h"

namespace ave {
namespace jni {

namespace {

bool CheckAndClearJavaException(JNIEnv* env, const char* operation) {
  if (!env || !env->ExceptionCheck()) {
    return false;
  }
  env->ExceptionDescribe();
  env->ExceptionClear();
  AVE_LOG(LS_ERROR) << "Java HTTP bridge exception in " << operation;
  return true;
}

}  // namespace

JavaHttpConnection::JavaHttpConnection(
    JNIEnv* env,
    const jni_zero::JavaRef<jobject>& j_connection)
    : j_connection_(env, j_connection) {}

bool JavaHttpConnection::Connect(
    const char* uri,
    const std::unordered_map<std::string, std::string>& headers) {
  JNIEnv* env = AttachCurrentThreadIfNeeded();
  if (!env || !j_connection_.obj()) {
    return false;
  }

  std::vector<std::string> header_keys;
  std::vector<std::string> header_values;
  header_keys.reserve(headers.size());
  header_values.reserve(headers.size());
  for (const auto& [key, value] : headers) {
    header_keys.push_back(key);
    header_values.push_back(value);
  }

  const jboolean connected = Java_HttpConnection_connect(
      env, j_connection_, std::string(uri ? uri : ""), header_keys,
      header_values);
  if (CheckAndClearJavaException(env, "HttpConnection.connect")) {
    return false;
  }
  return connected == JNI_TRUE;
}

void JavaHttpConnection::Disconnect() {
  JNIEnv* env = AttachCurrentThreadIfNeeded();
  if (!env || !j_connection_.obj()) {
    return;
  }
  Java_HttpConnection_disconnect(env, j_connection_);
  CheckAndClearJavaException(env, "HttpConnection.disconnect");
}

ssize_t JavaHttpConnection::ReadAt(off64_t offset, void* data, size_t size) {
  JNIEnv* env = AttachCurrentThreadIfNeeded();
  if (!env || !j_connection_.obj() || !data) {
    return -1;
  }

  const size_t clamped_size = std::min<size_t>(
      size, static_cast<size_t>(std::numeric_limits<jint>::max()));
  auto bytes =
      Java_HttpConnection_readAt(env, j_connection_, static_cast<jlong>(offset),
                                 static_cast<jint>(clamped_size));
  if (CheckAndClearJavaException(env, "HttpConnection.readAt") ||
      !bytes.obj()) {
    return -1;
  }

  const jsize length = env->GetArrayLength(bytes.obj());
  if (length > 0) {
    env->GetByteArrayRegion(bytes.obj(), 0, length, static_cast<jbyte*>(data));
    if (CheckAndClearJavaException(env, "GetByteArrayRegion")) {
      return -1;
    }
  }
  return static_cast<ssize_t>(length);
}

off64_t JavaHttpConnection::GetSize() {
  JNIEnv* env = AttachCurrentThreadIfNeeded();
  if (!env || !j_connection_.obj()) {
    return -1;
  }
  const jlong size = Java_HttpConnection_getSize(env, j_connection_);
  if (CheckAndClearJavaException(env, "HttpConnection.getSize")) {
    return -1;
  }
  return static_cast<off64_t>(size);
}

status_t JavaHttpConnection::GetMIMEType(std::string& mime_type) {
  JNIEnv* env = AttachCurrentThreadIfNeeded();
  if (!env || !j_connection_.obj()) {
    return NO_INIT;
  }
  mime_type = Java_HttpConnection_getMimeType(env, j_connection_);
  if (CheckAndClearJavaException(env, "HttpConnection.getMimeType")) {
    mime_type.clear();
    return UNKNOWN_ERROR;
  }
  return OK;
}

status_t JavaHttpConnection::GetUri(std::string& uri) {
  JNIEnv* env = AttachCurrentThreadIfNeeded();
  if (!env || !j_connection_.obj()) {
    return NO_INIT;
  }
  uri = Java_HttpConnection_getUri(env, j_connection_);
  if (CheckAndClearJavaException(env, "HttpConnection.getUri")) {
    uri.clear();
    return UNKNOWN_ERROR;
  }
  return OK;
}

JavaHttpProvider::JavaHttpProvider(JNIEnv* env,
                                   const jni_zero::JavaRef<jobject>& j_provider)
    : j_provider_(env, j_provider) {}

std::shared_ptr<HTTPConnection> JavaHttpProvider::CreateConnection() {
  JNIEnv* env = AttachCurrentThreadIfNeeded();
  if (!env || !j_provider_.obj()) {
    return nullptr;
  }

  auto j_connection = Java_HttpProvider_createConnection(env, j_provider_);
  if (CheckAndClearJavaException(env, "HttpProvider.createConnection") ||
      !j_connection.obj()) {
    return nullptr;
  }
  return std::make_shared<JavaHttpConnection>(env, j_connection);
}

bool JavaHttpProvider::SupportsScheme(const std::string& scheme) {
  JNIEnv* env = AttachCurrentThreadIfNeeded();
  if (!env || !j_provider_.obj()) {
    return false;
  }

  const jboolean supported =
      Java_HttpProvider_supportsScheme(env, j_provider_, scheme);
  if (CheckAndClearJavaException(env, "HttpProvider.supportsScheme")) {
    return false;
  }
  return supported == JNI_TRUE;
}

}  // namespace jni
}  // namespace ave
