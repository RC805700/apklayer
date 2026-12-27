package android.util.apk;

import android.system.OsConstants;
import java.io.FileDescriptor;
import java.io.FileInputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.channels.FileChannel;
import java.security.DigestException;

/* AOSP's MemoryMappedFileDataSource constructs the package-private java.nio.DirectByteBuffer
 * from android.util.apk. That works on Android's libcore, but on the host JDK the class and its
 * constructor are not visible across packages: Droid-ify's APK signature check died with
 * IllegalAccessError ("failed to access class java.nio.DirectByteBuffer"). Reading the same bytes
 * through the FileDescriptor into a heap ByteBuffer gives DataDigester the same view of the file. */
class MemoryMappedFileDataSource implements DataSource {
    private static final long MEMORY_PAGE_SIZE_BYTES = OsConstants._SC_PAGESIZE;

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
        ByteBuffer buf = ByteBuffer.allocate(size);
        long pos = mFilePosition + offset;
        /* FileInputStream over an existing descriptor: never close it (the caller owns mFd). */
        FileChannel channel = new FileInputStream(mFd).getChannel();
        while (buf.hasRemaining()) {
            int n = channel.read(buf, pos + buf.position());
            if (n < 0) throw new IOException("Failed to read " + size + " bytes at " + pos);
        }
        buf.flip();
        digester.consume(buf);
    }
}
