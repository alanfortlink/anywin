import java.util.Properties

// Phones that have the app under an older id keep it, and their pairing, with appId=… in android/local.properties.
val local = Properties().apply { rootProject.file("local.properties").takeIf { it.exists() }?.inputStream()?.use(::load) }

plugins { id("com.android.application") }

android {
    namespace = "local.anywin"
    compileSdk = 36
    defaultConfig {
        applicationId = providers.gradleProperty("appId").orNull ?: local.getProperty("appId", "io.github.alanfortlink.anywin")
        minSdk = 29
        targetSdk = 36
        versionCode = 10
        buildConfigField("String", "OLD_PREFS", "\"${providers.gradleProperty("oldPrefs").orNull ?: local.getProperty("oldPrefs", "")}\"")       // where its settings were under that older id
        versionName = rootProject.file("../VERSION").readText().trim()
    }
    buildTypes {
        // Signed with this Mac's debug key. Phones only take updates signed with the same one, so keep ~/.android/debug.keystore.
        release { signingConfig = signingConfigs.getByName("debug"); isMinifyEnabled = true; proguardFiles(getDefaultProguardFile("proguard-android-optimize.txt")) }
    }
    buildFeatures { buildConfig = true }
    compileOptions { sourceCompatibility = JavaVersion.VERSION_17; targetCompatibility = JavaVersion.VERSION_17 }
}

dependencies {
    implementation("com.google.zxing:core:3.5.3")     // reads the Mac's QR code
}
