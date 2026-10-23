package io.github.yoofa.avpdemo;

import android.content.Context;
import android.net.ConnectivityManager;
import android.net.DnsResolver;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.net.NetworkRequest;
import android.os.Build;
import android.os.SystemClock;
import android.util.Log;

import io.github.yoofa.avp.HttpConnection;
import io.github.yoofa.avp.HttpProvider;

import okhttp3.Dns;
import okhttp3.MediaType;
import okhttp3.OkHttpClient;
import okhttp3.Request;
import okhttp3.Response;
import okhttp3.ResponseBody;

import java.io.BufferedInputStream;
import java.io.IOException;
import java.net.InetAddress;
import java.net.MalformedURLException;
import java.net.ProtocolException;
import java.net.URL;
import java.net.UnknownHostException;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicReference;

/** MediaHTTPConnection-style streaming HTTP provider backed by OkHttp. */
public final class OkHttpHttpProvider implements HttpProvider {
    private static final String TAG = "OkHttpHttpProvider";
    private final ConnectivityManager connectivityManager;
    private final OkHttpClient client;

    public OkHttpHttpProvider(Context context) {
        Context appContext = context.getApplicationContext();
        connectivityManager =
                (ConnectivityManager) appContext.getSystemService(Context.CONNECTIVITY_SERVICE);
        client =
                new OkHttpClient.Builder()
                        .followRedirects(true)
                        .followSslRedirects(true)
                        .retryOnConnectionFailure(true)
                        .build();
    }

    @Override
    public HttpConnection createConnection() {
        return new StreamingConnection(client, connectivityManager);
    }

    @Override
    public boolean supportsScheme(String scheme) {
        if (scheme == null) {
            return false;
        }
        String normalized = scheme.toLowerCase(Locale.US);
        return "http".equals(normalized) || "https".equals(normalized);
    }

    private static final class StreamingConnection implements HttpConnection {
        // Keep enough data for audio and video reads to advance at different rates.
        private static final int BLOCK_SIZE = 1024 * 1024;
        private static final int CACHE_BLOCK_COUNT = 8;
        private static final int NETWORK_REQUEST_TIMEOUT_MS = 5_000;

        private final OkHttpClient baseClient;
        private final ConnectivityManager connectivityManager;
        private final Map<String, String> headers = new HashMap<>();
        private String requestUri = "";
        private String mimeType = "";
        private String resolvedUri = "";
        private long totalSize = -1;
        private final Block[] cache = new Block[CACHE_BLOCK_COUNT];

        private static final class Block {
            final byte[] data = new byte[BLOCK_SIZE];
            long offset = -1;
            int size;

            boolean contains(long position) {
                return offset >= 0 && position >= offset && position - offset < size;
            }
        }

        StreamingConnection(OkHttpClient baseClient, ConnectivityManager connectivityManager) {
            this.baseClient = baseClient;
            this.connectivityManager = connectivityManager;
        }

        @Override
        public synchronized boolean connect(
                String uri, String[] headerKeys, String[] headerValues) {
            disconnect();
            if (uri == null) {
                Log.w(TAG, "connect: null uri");
                return false;
            }

            try {
                new URL(uri);
            } catch (MalformedURLException e) {
                Log.w(TAG, "connect: invalid uri=" + uri + " exception=" + e);
                disconnect();
                return false;
            }

            requestUri = uri;
            resolvedUri = uri;
            headers.clear();
            int headerCount =
                    Math.min(
                            headerKeys != null ? headerKeys.length : 0,
                            headerValues != null ? headerValues.length : 0);
            for (int i = 0; i < headerCount; ++i) {
                String key = headerKeys[i];
                String value = headerValues[i];
                if (key == null || value == null) {
                    continue;
                }
                headers.put(key, value);
            }
            return true;
        }

        @Override
        public synchronized void disconnect() {
            Arrays.fill(cache, null);
            headers.clear();
            requestUri = "";
            mimeType = "";
            resolvedUri = "";
            totalSize = -1;
        }

        @Override
        public synchronized byte[] readAt(long offset, int size) {
            if (offset < 0
                    || size <= 0
                    || requestUri.isEmpty()
                    || (totalSize >= 0 && offset >= totalSize)) {
                return new byte[0];
            }

            try {
                Block block = getCachedBlock(offset);
                if (block == null) {
                    block = fetchBlockLocked(offset - offset % BLOCK_SIZE);
                    if (!block.contains(offset)
                            && offset > block.offset
                            && (totalSize < 0 || offset < totalSize)) {
                        // Some servers cap 206 responses below the requested block size.
                        block = fetchBlockLocked(offset);
                    }
                }
                if (!block.contains(offset)) {
                    return new byte[0];
                }
                int start = (int) (offset - block.offset);
                int count = Math.min(size, block.size - start);
                return Arrays.copyOfRange(block.data, start, start + count);
            } catch (IOException e) {
                Log.w(TAG, "readAt failed: offset=" + offset + " size=" + size, e);
                return null;
            }
        }

        @Override
        public synchronized long getSize() {
            if (requestUri.isEmpty()) {
                return -1;
            }
            if (cache[0] == null) {
                try {
                    fetchBlockLocked(0);
                } catch (IOException e) {
                    Log.w(TAG, "getSize failed: uri=" + requestUri + " exception=" + e);
                    return -1;
                }
            }
            return totalSize;
        }

        @Override
        public synchronized String getMimeType() {
            if (requestUri.isEmpty()) {
                return "";
            }
            if (cache[0] == null) {
                try {
                    fetchBlockLocked(0);
                } catch (IOException e) {
                    Log.w(TAG, "getMimeType failed: uri=" + requestUri + " exception=" + e);
                    return "application/octet-stream";
                }
            }
            return mimeType;
        }

        @Override
        public synchronized String getUri() {
            return resolvedUri;
        }

        private Block getCachedBlock(long offset) {
            for (int i = 0; i < cache.length; ++i) {
                Block block = cache[i];
                if (block != null && block.contains(offset)) {
                    promoteBlock(block, i);
                    return block;
                }
            }
            return null;
        }

        private void promoteBlock(Block block, int index) {
            System.arraycopy(cache, 0, cache, 1, index);
            cache[0] = block;
        }

        private Block fetchBlockLocked(long offset) throws IOException {
            Network network = getUsableNetwork();
            if (network != null && connectivityManager != null) {
                boolean bound = connectivityManager.bindProcessToNetwork(network);
                if (!bound) {
                    Log.w(TAG, "fetchBlock: failed to bind process to selected network");
                }
            }

            Request.Builder requestBuilder = new Request.Builder().url(requestUri);
            for (Map.Entry<String, String> entry : headers.entrySet()) {
                requestBuilder.header(entry.getKey(), entry.getValue());
            }
            long end = offset + Math.min(BLOCK_SIZE - 1L, Long.MAX_VALUE - offset);
            requestBuilder.header("Accept-Encoding", "identity");
            requestBuilder.header("Range", "bytes=" + offset + "-" + end);

            int last = cache.length - 1;
            Block block = cache[last] != null ? cache[last] : new Block();
            block.offset = -1;
            block.size = 0;
            long startedMs = SystemClock.elapsedRealtime();
            try (Response response =
                    buildClientForNetwork(network).newCall(requestBuilder.build()).execute()) {
                ResponseBody body = response.body();
                int code = response.code();
                if (body == null) {
                    throw new IOException("empty response body");
                }
                long length = extractTotalSize(response, body, code);
                if (code == 416 && length >= 0 && offset >= length) {
                    totalSize = length;
                } else if (code == 200 || code == 206) {
                    int limit =
                            code == 206
                                    ? getRangeLength(response, offset, end, length)
                                    : BLOCK_SIZE;
                    BufferedInputStream stream = new BufferedInputStream(body.byteStream());
                    if (code == 200) {
                        // The server returned the full representation. Read and discard the prefix.
                        skipToOffset(stream, offset);
                    }
                    while (block.size < limit) {
                        int count = stream.read(block.data, block.size, limit - block.size);
                        if (count < 0) {
                            if (code == 200 && length < 0) {
                                length = offset + block.size;
                            }
                            break;
                        }
                        block.size += count;
                    }
                    if (code == 206 && block.size != limit) {
                        throw new IOException("truncated HTTP range");
                    }
                    if (length >= 0) {
                        totalSize = length;
                    }
                    resolvedUri = response.request().url().toString();
                    MediaType contentType = body.contentType();
                    mimeType = contentType != null ? contentType.toString() : "";
                    if (mimeType.isEmpty()) {
                        String headerMimeType = response.header("Content-Type");
                        mimeType = headerMimeType != null ? headerMimeType : "";
                    }
                } else {
                    throw new IOException("unexpected HTTP status " + code);
                }

                Log.d(
                        TAG,
                        "HTTP block offset="
                                + offset
                                + " status="
                                + code
                                + " bytes="
                                + block.size
                                + " elapsed_ms="
                                + (SystemClock.elapsedRealtime() - startedMs));
            }
            block.offset = offset;
            promoteBlock(block, last);
            return block;
        }

        private static int getRangeLength(Response response, long offset, long end, long total)
                throws ProtocolException {
            String range = response.header("Content-Range");
            if (range != null && range.startsWith("bytes ")) {
                int dash = range.indexOf('-', 6);
                int slash = range.indexOf('/', 6);
                if (dash >= 0 && slash > dash) {
                    try {
                        long start = Long.parseLong(range.substring(6, dash));
                        long last = Long.parseLong(range.substring(dash + 1, slash));
                        if (start == offset
                                && last >= start
                                && last <= end
                                && (total < 0 || last < total)) {
                            return (int) (last - start + 1);
                        }
                    } catch (NumberFormatException ignored) {
                    }
                }
            }
            throw new ProtocolException("invalid Content-Range: " + range);
        }

        private static void skipToOffset(BufferedInputStream stream, long offset)
                throws IOException {
            long remaining = offset;
            while (remaining > 0) {
                long skipped = stream.skip(remaining);
                if (skipped == 0) {
                    if (stream.read() < 0) {
                        throw new IOException("end of response before requested offset " + offset);
                    }
                    skipped = 1;
                }
                remaining -= skipped;
            }
        }

        private OkHttpClient buildClientForNetwork(Network network) {
            if (network == null) {
                return baseClient;
            }
            return baseClient
                    .newBuilder()
                    .dns(hostname -> resolveHostname(network, hostname))
                    .build();
        }

        private List<InetAddress> resolveHostname(Network network, String hostname)
                throws UnknownHostException {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q && network != null) {
                try {
                    List<InetAddress> resolved = queryDnsResolver(network, hostname);
                    if (!resolved.isEmpty()) {
                        return resolved;
                    }
                } catch (UnknownHostException e) {
                    Log.w(
                            TAG,
                            "resolveHostname: DnsResolver fallback for "
                                    + hostname
                                    + " exception="
                                    + e);
                }
            }
            return Dns.SYSTEM.lookup(hostname);
        }

        private List<InetAddress> queryDnsResolver(Network network, String hostname)
                throws UnknownHostException {
            AtomicReference<List<InetAddress>> result = new AtomicReference<>();
            AtomicReference<Exception> error = new AtomicReference<>();
            CountDownLatch latch = new CountDownLatch(1);

            DnsResolver.Callback<List<InetAddress>> callback =
                    new DnsResolver.Callback<List<InetAddress>>() {
                        @Override
                        public void onAnswer(List<InetAddress> answer, int rcode) {
                            if (answer != null && !answer.isEmpty()) {
                                result.set(new ArrayList<>(answer));
                            }
                            latch.countDown();
                        }

                        @Override
                        public void onError(DnsResolver.DnsException e) {
                            error.set(e);
                            latch.countDown();
                        }
                    };

            try {
                DnsResolver.getInstance()
                        .query(
                                network,
                                hostname,
                                DnsResolver.FLAG_EMPTY,
                                Runnable::run,
                                null,
                                callback);
                if (!latch.await(NETWORK_REQUEST_TIMEOUT_MS, TimeUnit.MILLISECONDS)) {
                    throw new UnknownHostException("DnsResolver timeout for " + hostname);
                }
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
                UnknownHostException hostException =
                        new UnknownHostException("DnsResolver interrupted for " + hostname);
                hostException.initCause(e);
                throw hostException;
            } catch (RuntimeException e) {
                UnknownHostException hostException =
                        new UnknownHostException("DnsResolver failed for " + hostname);
                hostException.initCause(e);
                throw hostException;
            }

            if (result.get() != null) {
                return result.get();
            }

            if (error.get() != null) {
                UnknownHostException hostException =
                        new UnknownHostException(
                                "DnsResolver error for " + hostname + ": " + error.get());
                hostException.initCause(error.get());
                throw hostException;
            }

            return new ArrayList<>();
        }

        private Network getUsableNetwork() {
            if (connectivityManager == null) {
                return null;
            }

            Network activeNetwork = connectivityManager.getActiveNetwork();
            if (hasInternetCapability(activeNetwork)) {
                return activeNetwork;
            }

            Network[] networks = connectivityManager.getAllNetworks();
            if (networks != null) {
                for (Network network : networks) {
                    if (hasInternetCapability(network)) {
                        return network;
                    }
                }
            }

            return requestNetworkBlocking();
        }

        private boolean hasInternetCapability(Network network) {
            if (network == null || connectivityManager == null) {
                return false;
            }
            NetworkCapabilities capabilities = connectivityManager.getNetworkCapabilities(network);
            return capabilities != null
                    && capabilities.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET);
        }

        private Network requestNetworkBlocking() {
            if (connectivityManager == null) {
                return null;
            }

            AtomicReference<Network> networkRef = new AtomicReference<>();
            CountDownLatch latch = new CountDownLatch(1);
            ConnectivityManager.NetworkCallback callback =
                    new ConnectivityManager.NetworkCallback() {
                        @Override
                        public void onAvailable(Network network) {
                            if (hasInternetCapability(network)
                                    && networkRef.compareAndSet(null, network)) {
                                latch.countDown();
                            }
                        }

                        @Override
                        public void onUnavailable() {
                            latch.countDown();
                        }
                    };

            try {
                NetworkRequest request =
                        new NetworkRequest.Builder()
                                .addCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)
                                .build();
                connectivityManager.requestNetwork(request, callback);
                latch.await(NETWORK_REQUEST_TIMEOUT_MS, TimeUnit.MILLISECONDS);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            } catch (Exception e) {
                Log.w(TAG, "requestNetworkBlocking failed: exception=" + e);
            } finally {
                try {
                    connectivityManager.unregisterNetworkCallback(callback);
                } catch (Exception ignored) {
                }
            }
            return networkRef.get();
        }

        private static long extractTotalSize(Response response, ResponseBody body, int code) {
            if (code == 206 || code == 416) {
                String contentRange = response.header("Content-Range");
                if (contentRange != null) {
                    int lastSlash = contentRange.lastIndexOf('/');
                    if (lastSlash >= 0 && lastSlash + 1 < contentRange.length()) {
                        String total = contentRange.substring(lastSlash + 1).trim();
                        if (!"*".equals(total)) {
                            try {
                                return Long.parseLong(total);
                            } catch (NumberFormatException ignored) {
                            }
                        }
                    }
                }
                return -1;
            }
            return body.contentLength();
        }
    }
}
