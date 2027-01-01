// One block in flight per worker. Separate workers let browsers that
// serialize WebCrypto calls on each thread check several blocks at once.
self.onmessage = async ({data}) => {
    try {
        const digest = await crypto.subtle.digest('SHA-256', data);
        self.postMessage(digest, [digest]);
    } catch {
        self.postMessage(null);
    }
};
