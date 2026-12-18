package pxprpc.extend;

import pxprpc.base.FuncMap;
import pxprpc.base.PxpCallable;

import java.util.Map;
import java.util.concurrent.ConcurrentHashMap;

public class DefaultFuncMap implements FuncMap {
    //recommand use synchronized (registered) to ensure thread-safe.
    public static Map<String,Object> registered=new ConcurrentHashMap<>();
    public static BuiltInFuncList builtIn=new BuiltInFuncList();

    public static DefaultFuncMap defaultInstance=new DefaultFuncMap();
    public static FuncMap getDefault(){
        registered.putIfAbsent("builtin", builtIn);
        registered.putIfAbsent("pxprpc_pp", new PxprpcPPFuncList());
        return defaultInstance;
    }
    @Override
    public PxpCallable get(String name) {
        if(name==null){
            return null;
        }
        Object direct=registered.get(name);
        if(direct instanceof PxpCallable){
            return (PxpCallable) direct;
        }
        int namespaceDelim = name.lastIndexOf(".");
        if(namespaceDelim<=0){
            /*No namespace part, just report "not found".*/
            return null;
        }
        String namespace = name.substring(0, namespaceDelim);
        String func = name.substring(namespaceDelim + 1);
        Object obj = registered.get(namespace);
        if (obj != null) {
            return builtIn.getBoundMethod(obj, func);
        }
        return null;
    }
}
