package android.util.apk;

import android.system.ErrnoException;
import android.system.Os;
import java.io.FileDescriptor;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.security.DigestException;

/* AOSP's MemoryMappedFileDataSource constructs the package-private java.nio.DirectByteBuffer
 * from android.util.apk. That works on Android's libcore, but on the host JDK the class and its
 * constructor are not visible across packages: Droid-ify's APK signature check died with
 * IllegalAccessError ("failed to access class java.nio.DirectByteBuffer"). Read the same bytes
 * through Os.pread as android.util.apk.ReadFileDataSource does. */
class MemoryMappedFileDataSource implements DataSource {
    private static final int CHUNK_SIZE = 1 << 20;

    private final FileDescriptor mFd;
    private final long mFilePosition;
    private final long mSize;

    MemoryMappedFileDataSource(FileDescriptor fd, long filePosition, long size) {
        mFd = fd;
        mFilePosition = filePosition;
        mSize = size;
    }

    @Override public long size() { return mSize; }

    @Override public void feedIntoDataDigester(DataDigester digester, long offset, int size) throws IOException, DigestException {
        byte[] buf = new byte[Math.min(size, CHUNK_SIZE)];
        long pos = mFilePosition + offset, end = pos + size;
        while (pos < end) {
            int want = (int)Math.min(buf.length, end - pos);
            int got;
            try { got = Os.pread(mFd, buf, 0, want, pos); }
            catch (ErrnoException e) { throw new IOException("Failed to read " + size + " bytes at " + pos, e); }
            if (got <= 0) throw new IOException("Failed to read " + size + " bytes at " + pos);
            digester.consume(ByteBuffer.wrap(buf, 0, got));
            pos += got;
        }
    }
}
