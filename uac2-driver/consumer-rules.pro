# Preserve JNI entry points for :uac2-driver
-keep class com.tonex.uac2.NativeUac2Bridge {
    *;
}
-keepclasseswithmembernames class * {
    native <methods>;
}
