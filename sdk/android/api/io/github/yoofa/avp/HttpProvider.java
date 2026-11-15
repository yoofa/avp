/*
 * Copyright (C) 2026 youfa <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

package io.github.yoofa.avp;

import org.jni_zero.CalledByNativeUnchecked;
import org.jni_zero.JniType;

/** Java-side HTTP provider factory used by the native HTTP bridge. */
public interface HttpProvider {
    @CalledByNativeUnchecked
    HttpConnection createConnection();

    @CalledByNativeUnchecked
    boolean supportsScheme(@JniType("std::string") String scheme);
}
