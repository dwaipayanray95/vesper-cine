plugins {
    id("com.android.application")
    // The Flutter Gradle Plugin must be applied after the Android and Kotlin Gradle plugins.
    id("dev.flutter.flutter-gradle-plugin")
    id("com.google.gms.google-services")
    id("com.google.firebase.crashlytics")
}

// google-services.json is the Firebase project's config. The committed one is
// a placeholder (project "vesper-placeholder") so every build compiles; replace
// it with the file downloaded from the real Firebase project. Only then are
// mapping / native symbol files uploaded (the upload would fail otherwise).
val firebaseIsReal = !file("google-services.json").readText().contains("vesper-placeholder")

val isProfileBuild = gradle.startParameter.taskNames.any { it.contains("Profile", ignoreCase = true) }
// LiteRT (NPU Probe, later NPU noise reduction): on by default in profile (test) builds only.
// enableLiteRtNpu also packs the Google Tensor NPU runtime (public Maven since LiteRT 2.3.0) into
// the APK, so a sideloaded test APK can use the Pixel 10's NPU; it follows enableLiteRt.
val enableLiteRt = (project.findProperty("enableLiteRt") as? String)?.toBoolean() ?: isProfileBuild
val enableLiteRtNpu = (project.findProperty("enableLiteRtNpu") as? String)?.toBoolean() ?: enableLiteRt
// Must match the ai-edge-litert Python packages that compile the NPU models (tools/npu/compile_tensor.py).
val liteRtVersion = "2.5.0"

android {
    namespace = "com.theawesomeray.vespercine"
    compileSdk = flutter.compileSdkVersion
    ndkVersion = flutter.ndkVersion

    // The NPU runtime is found by LiteRT in nativeLibraryDir (BuiltinNpuAcceleratorProvider), which
    // stays empty when native libraries are kept uncompressed inside the APK (the default): extract them on install.
    if (enableLiteRtNpu) {
        packaging { jniLibs { useLegacyPackaging = true } }
    }

    sourceSets.getByName("main").kotlin.srcDir(
        if (enableLiteRt || enableLiteRtNpu) "src/litert/kotlin" else "src/noLitert/kotlin"
    )

    firebaseCrashlytics {
        mappingFileUploadEnabled = firebaseIsReal
        nativeSymbolUploadEnabled = firebaseIsReal
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    defaultConfig {
        applicationId = "com.theawesomeray.vespercine"
        // Android 12+ (owner's decision, Dec 2026): LiteRT's NPU runtime and Play AI Packs need API 31.
        minSdk = 31
        targetSdk = flutter.targetSdkVersion
        versionCode = flutter.versionCode
        versionName = flutter.versionName
        // AdMob app id from the repository variable VESPER_ADMOB_APP_ID; without it
        // Google's public test id is used (test ads only, no revenue).
        manifestPlaceholders["admobAppId"] =
            System.getenv("VESPER_ADMOB_APP_ID")?.takeIf { it.isNotBlank() }
                ?: "ca-app-pub-3940256099942544~3347511713"

        externalNativeBuild {
            cmake {
                cppFlags += "-std=c++20"
                arguments += listOf("-DANDROID_STL=c++_shared")
            }
        }
        ndk {
            abiFilters += listOf("arm64-v8a", "x86_64")
        }
    }

    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
            version = "3.22.1"
        }
    }

    // One fixed key for every build (local and GitHub Actions), so a new APK
    // installs over the previous one instead of failing with a signature
    // mismatch (each CI machine otherwise generates its own random debug key).
    // It's a tester key committed to the repo on purpose. Redefining the
    // standard "debug" config covers debug, profile and release builds.
    // The Play Store bundle is signed with a separate private "upload" key
    // that only exists as GitHub Actions secrets (see docs/PLAY_RELEASE.md):
    // it is used when VESPER_UPLOAD_KEYSTORE is set, otherwise release builds
    // fall back to the tester key so local builds keep working.
    signingConfigs {
        getByName("debug") {
            storeFile = file("vesper-dev.jks")
            storePassword = "vesperdev"
            keyAlias = "vesper"
            keyPassword = "vesperdev"
        }
        val uploadStore = System.getenv("VESPER_UPLOAD_KEYSTORE")
        if (!uploadStore.isNullOrEmpty()) {
            create("upload") {
                storeFile = file(uploadStore)
                storePassword = System.getenv("VESPER_UPLOAD_STORE_PASSWORD")
                keyAlias = System.getenv("VESPER_UPLOAD_KEY_ALIAS")
                keyPassword = System.getenv("VESPER_UPLOAD_KEY_PASSWORD")
            }
        }
    }

    buildTypes {
        release {
            signingConfig = signingConfigs.findByName("upload")
                ?: signingConfigs.getByName("debug")
        }
    }
}

kotlin {
    compilerOptions {
        jvmTarget = org.jetbrains.kotlin.gradle.dsl.JvmTarget.JVM_17
    }
}

flutter {
    source = "../.."
}

dependencies {
    // Native (C++) crash reports: the Flutter plugin only brings the Java part.
    // Keep the BoM in step with firebase_core's FirebaseSDKVersion.
    implementation(platform("com.google.firebase:firebase-bom:34.19.0"))
    implementation("com.google.firebase:firebase-crashlytics-ndk")
    // FileProvider (Send calibration, 0.29.0); Gradle picks the newest version already pulled in.
    implementation("androidx.core:core:1.12.0")

    // LiteRT: Kotlin CompiledModel API + CPU runtime (litert), GPU accelerator (litert-gpu) and the
    // Google Tensor NPU dispatch library (litert-npu-runtime-google-tensor). The Maven AARs ship no
    // C/C++ headers or Prefab, so the app uses the Kotlin API (src/litert/kotlin/NpuProbe.kt).
    if (enableLiteRt || enableLiteRtNpu) {
        implementation("com.google.ai.edge.litert:litert:$liteRtVersion")
        implementation("com.google.ai.edge.litert:litert-gpu:$liteRtVersion")
    }
    if (enableLiteRtNpu) {
        implementation("com.google.ai.edge.litert:litert-npu-runtime-google-tensor:$liteRtVersion")
    }
}
