package pxprpc.base;

import java.io.Closeable;

public class PxpRef {
	public int index;
	public Object object1;
	public Closeable onFree;
	public PxpRef nextFree;
	/* true when this ref is inside the free list and must not be freed twice. */
	public boolean freed=true;
	public PxpRef(int index) {
		this.index=index;
	}
	public Object get() {
		return this.object1;
	}
	public void set(Object obj,Closeable onFree){
		this.object1 =obj;
		this.onFree=onFree;
		this.freed=false;
	}
	public void free(){
		if(this.freed)return;
		this.freed=true;
		if(onFree!=null){
			try{
				onFree.close();
			}catch(Exception ignored){}
			this.onFree=null;
		}
		this.object1 =null;
	}
}
