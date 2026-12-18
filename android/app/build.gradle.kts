import org.gradle.api.tasks.Sync

plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
    id("org.jetbrains.kotlin.plugin.compose")
}

val webrtcDeps = layout.buildDirectory.dir("webrtc-deps")

android {
    namespace = "com.infinityedge.game"
    compileSdk = 35
    ndkVersion = "27.2.12479018"

    defaultConfig {
        applicationId = "com.infinityedge.game"
        minSdk = 26
        targetSdk = 35
        versionCode = 39
        versionName = "1.1.34"
        val shopSeller = (System.getenv("VITE_IE_SHOP_LUD16") ?: "").replace("\"", "")
        buildConfigField("String", "SHOP_LUD16", "\"$shopSeller\"")
        ndk {
            abiFilters += listOf("arm64-v8a", "x86_64")
        }
        externalNativeBuild {
            cmake {
                cppFlags += listOf("-std=c++17")
                arguments += listOf(
                    "-DANDROID_STL=c++_shared",
                    "-DIE_WEBRTC_DEPS=${webrtcDeps.get().asFile.absolutePath}",
                )
            }
        }
    }
    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
            version = "3.22.1"
        }
    }
    buildFeatures {
        compose = true
        prefab = true
        buildConfig = true
    }
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
    kotlinOptions {
        jvmTarget = "17"
    }
    buildTypes {
        release {
            isMinifyEnabled = false
        }
    }
    packaging {
        jniLibs.useLegacyPackaging = false
    }
}

val sharedRoot = rootProject.projectDir.resolve("../shared").canonicalFile
val generatedAssets = layout.buildDirectory.dir("generated/ieAssets")

val prepareSharedAssets by tasks.registering(Sync::class) {
    from(sharedRoot.resolve("assets")) { into("assets") }
    from(sharedRoot.resolve("config")) { into("config") }
    into(generatedAssets)
}

val buildShaders by tasks.registering(Exec::class) {
    workingDir = rootProject.projectDir.resolve("..")
    val outDir = layout.buildDirectory.dir("shader-out").get().asFile
    commandLine("node", "tools/shader-build.mjs", "--out", outDir.absolutePath)
    doFirst { outDir.deleteRecursively() }
}

val prepareWebRtcDeps by tasks.registering(Exec::class) {
    commandLine(
        "node",
        rootProject.projectDir.resolve("../tools/prepare-android-webrtc.mjs").absolutePath,
        webrtcDeps.get().asFile.absolutePath,
    )
}
tasks.configureEach {
    if (name.startsWith("configureCMake") || name.startsWith("buildCMake")) {
        dependsOn(prepareWebRtcDeps)
    }
}

val packageShaders by tasks.registering(Sync::class) {
    // prepareSharedAssets Syncs the generated-assets root and deletes stale
    // entries there, so it must always run before the shaders are copied in.
    dependsOn(buildShaders, prepareSharedAssets)
    mustRunAfter(prepareSharedAssets)
    from(layout.buildDirectory.dir("shader-out/vulkan")) {
        include("**/*.spv")
        include("shader_layout.json")
    }
    into(generatedAssets.map { it.dir("shaders") })
}

val prepareIeAssets by tasks.registering {
    dependsOn(prepareSharedAssets, packageShaders)
}

android.sourceSets.getByName("main").assets.srcDir(generatedAssets)
tasks.named("preBuild") {
    dependsOn(prepareIeAssets)
}

dependencies {
    implementation("androidx.core:core-ktx:1.15.0")
    implementation("androidx.activity:activity-compose:1.10.0")
    implementation("androidx.lifecycle:lifecycle-runtime-ktx:2.8.7")
    implementation(platform("androidx.compose:compose-bom:2025.02.00"))
    implementation("androidx.compose.ui:ui")
    implementation("androidx.compose.ui:ui-graphics")
    implementation("androidx.compose.material3:material3")
    implementation("androidx.appcompat:appcompat:1.7.0")
    implementation("androidx.games:games-activity:4.4.2")
    implementation("androidx.games:games-frame-pacing:2.1.3")
    implementation("com.squareup.okhttp3:okhttp:4.12.0")
    implementation("com.google.code.gson:gson:2.11.0")
    testImplementation("junit:junit:4.13.2")
}
