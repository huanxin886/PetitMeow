plugins {
    id("maafw.android.library")
    alias(libs.plugins.kotlin.serialization)
}

android {
    namespace = "io.github.huanxin886.petitmeow.core"
}

dependencies {
    implementation(libs.androidx.core.ktx)
    implementation(libs.kotlinx.serialization.json)

    testImplementation(libs.junit)
    testImplementation(libs.kotlinx.coroutines.test)
}
