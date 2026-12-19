package pxprpc.runtimebridge;

import pxprpc.base.AbstractIo;
import pxprpc.base.Utils;

import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.charset.Charset;

public class Io implements AbstractIo {
    public static final Charset charset=Charset.forName("utf-8");
    public long nativeId;
    public volatile boolean closed=false;
    /*send and receive may block, so they must not share one lock.*/
    protected final Object sendLock=new Object();
    protected final Object receiveLock=new Object();
    public static String readByteBufferString(ByteBuffer b){
        /*Stop at the first '\0', otherwise the previous error message tail will be included.*/
        int start=b.position();
        int end=start;
        int limit=b.limit();
        while(end<limit && b.get(end)!=0){
            end++;
        }
        byte[] r=new byte[end-start];
        for(int i=0;i<r.length;i++){
            r[i]=b.get(start+i);
        }
        return new String(r,charset);
    }
    public static void clearErrorString(ByteBuffer b){
        Utils.setPos(b,0);
        b.put((byte)0);
        Utils.setPos(b,0);
    }
    public static void checkErrorString(ByteBuffer b) throws IOException{
        Utils.setPos(b,0);
        boolean hasError=b.get()!=0;
        Utils.setPos(b,0);
        if(hasError){
            throw new IOException(readByteBufferString(b));
        }
    }
    public ByteBuffer sendError=ByteBuffer.allocateDirect(256);
    public ByteBuffer receiveError=ByteBuffer.allocateDirect(256);
    @Override
    public void send(ByteBuffer[] buffs) throws IOException {
        synchronized (sendLock){
            if(closed)throw new IOException("closed.");
            int size=0;
            for(int i=0;i<buffs.length;i++){
                size+=buffs[i].remaining();
            }
            ByteBuffer b = ByteBuffer.allocateDirect(size);
            for(int i=0;i<buffs.length;i++) {
                /*duplicate to avoid consuming the caller's buffer.*/
                b.put(buffs[i].duplicate());
            }
            clearErrorString(sendError);
            NativeHelper.ioSend(nativeId,b,sendError);
            checkErrorString(sendError);
        }
    }

    /*Send multiple packets in one native call. Each packet is an array of
      ByteBuffers, like send(). Packets are sent in order.*/
    public void sendMulti(ByteBuffer[]... packets) throws IOException {
        synchronized (sendLock){
            if(closed)throw new IOException("closed.");
            if(packets==null||packets.length==0)return;
            int count=packets.length;
            int[] lengths=new int[count];
            int total=0;
            for(int i=0;i<count;i++){
                ByteBuffer[] parts=packets[i];
                int size=0;
                if(parts!=null){
                    for(int j=0;j<parts.length;j++){
                        size+=parts[j].remaining();
                    }
                }
                lengths[i]=size;
                total+=size;
            }
            ByteBuffer b=ByteBuffer.allocateDirect(total>0?total:1);
            for(int i=0;i<count;i++){
                ByteBuffer[] parts=packets[i];
                if(parts!=null){
                    for(int j=0;j<parts.length;j++){
                        b.put(parts[j].duplicate());
                    }
                }
            }
            clearErrorString(sendError);
            NativeHelper.ioSendMulti(nativeId,b,lengths,sendError);
            checkErrorString(sendError);
        }
    }

    @Override
    public ByteBuffer receive() throws IOException {
        synchronized (receiveLock){
            if(closed)throw new IOException("closed.");
            clearErrorString(receiveError);
            ByteBuffer recv=NativeHelper.ioReceive(nativeId,receiveError);
            try{
                checkErrorString(receiveError);
                if(recv==null){
                    return ByteBuffer.allocate(0);
                }
                ByteBuffer copy=ByteBuffer.allocate(recv.remaining());
                copy.put(recv);
                Utils.setPos(copy,0);
                return copy;
            }finally{
                if(recv!=null){
                    NativeHelper.ioBufFree(nativeId,recv);
                }
            }
        }
    }

    @Override
    public void close() {
        synchronized (sendLock){
            if(this.closed)return;
            /*Only close once, to avoid UAF crash, and make sure no send is in progress.*/
            this.closed=true;
        }
        NativeHelper.ioClose(nativeId);
    }
}
