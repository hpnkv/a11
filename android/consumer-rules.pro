# Keep JNI entry points and classes resolved from native code.
-keep class a11.A11Exception {
    public <init>(int, java.lang.String);
}
-keep class a11.internal.NativeApi {
    native <methods>;
}
-keep class a11.android.AndroidTrustBridge {
    public boolean verify(byte[][], java.lang.String);
}
-keep class a11.android.AndroidAudioBridge {
    public java.lang.String[] listInputDevices();
}
-keep class a11.android.AndroidWebRenderer {
    public java.lang.String[] render(java.lang.String, java.lang.String, int, long, boolean);
}
