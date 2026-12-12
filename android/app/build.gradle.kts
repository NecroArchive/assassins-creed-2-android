plugins { id("com.android.application") }

android {
    namespace = "ch.plum.ac2recomp"
    compileSdk = 35
    ndkVersion = "27.3.13750724"   // the NDK tools/build_android_so.sh uses; AGP strips libacrecomp.so with it
    buildToolsVersion = "35.0.0"
    defaultConfig {
        applicationId = "ch.plum.ac2recomp"
        minSdk = 29
        targetSdk = 35
        versionCode = 19
        versionName = "0.1.18"
        ndk { abiFilters += "arm64-v8a" }
    }
    // libacrecomp.so (runtime + lifted game code) is prebuilt locally with the
    // NDK from the user's own AssassinsCreedIIGame.exe; see port/RECOMP_STATUS.md.
    packaging {
        jniLibs {
            useLegacyPackaging = false
            keepDebugSymbols += "**/libvulkan_turnip.so"
        }
    }
    buildTypes {
        getByName("debug") { isDebuggable = true }
    }
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
}
