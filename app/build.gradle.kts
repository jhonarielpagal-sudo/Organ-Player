plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

android {
    namespace = "com.example.organplayer"
    compileSdk = 34

    defaultConfig {
        // Separate id from the old v0.6.3 app, so both can be installed side by side for comparison.
        applicationId = "com.example.organplayer.v01"
        minSdk = 29                       // native AMidi needs Android 10+ (the tablet has Android 11)
        targetSdk = 34
        versionCode = 1
        versionName = "0.1.0-step4"
        ndk { abiFilters += listOf("arm64-v8a", "armeabi-v7a") }
        externalNativeBuild {
            cmake {
                cppFlags += "-std=c++17"
                arguments += "-DANDROID_STL=c++_shared"   // needed by Oboe
            }
        }
    }

    buildFeatures { prefab = true }       // needed by Oboe

    // Step 4 has no samples: do NOT pack app/src/main/assets (418 MB) into the APK.
    sourceSets {
        getByName("main") {
            assets.setSrcDirs(emptyList<String>())
        }
    }

    buildTypes {
        release {
            isMinifyEnabled = false
            signingConfig = signingConfigs.getByName("debug")
        }
    }
    lint { checkReleaseBuilds = false }

    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
            version = "3.22.1"
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
    kotlinOptions { jvmTarget = "17" }
}

dependencies {
    implementation("com.google.oboe:oboe:1.9.0")
}
