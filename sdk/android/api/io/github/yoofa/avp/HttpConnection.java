/*
 * Copyright (C) 2026 youfa <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

package io.github.yoofa.avp;

import org.jni_zero.CalledByNativeUnchecked;
import org.jni_zero.JniType;

/** Java-side HTTP connection used by the native HTTP bridge. */
public interface HttpConnection {
    @CalledByNativeUnchecked
    boolean connect(
            @JniType("std::string") String uri,
            @JniType("std::vector<std::string>") String[] headerKeys,
            @JniType("std::vector<std::string>") String[] headerValues);

    @CalledByNativeUnchecked
    void disconnect();

    @CalledByNativeUnchecked
    byte[] readAt(long offset, int size);

    @CalledByNativeUnchecked
    long getSize();

    @CalledByNativeUnchecked
    @JniType("std::string")
    String getMimeType();

    @CalledByNativeUnchecked
    @JniType("std::string")
    String getUri();
}
