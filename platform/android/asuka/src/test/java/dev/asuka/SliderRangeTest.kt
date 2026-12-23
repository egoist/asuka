package dev.asuka

import android.app.Application
import androidx.test.core.app.ApplicationProvider
import com.google.android.material.slider.Slider
import org.junit.Assert.assertEquals
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config

// A slider's range that moves past its old one, as the core sends it: the
// value again after each bound, the first while the min is over the old max.
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [35])
class SliderRangeTest {
    @Test fun aRangeMovesPastTheOldOne() {
        val rt = AsukaRuntime(ApplicationProvider.getApplicationContext<Application>()) {}
        rt.create(1, AsukaKind.SLIDER)
        val (min, max, value) = listOf(AsukaProp.Slider.MIN, AsukaProp.Slider.MAX, AsukaProp.Slider.VALUE)
        for ((prop, v) in listOf(min to 50.0, max to 150.0, value to 130.0)) rt.propFloat(1, prop, v)
        for ((prop, v) in listOf(min to 200.0, value to 300.0, max to 400.0, value to 300.0)) rt.propFloat(1, prop, v)
        val s = rt.nodes[1]!!.view as Slider
        assertEquals(listOf(200f, 300f, 400f), listOf(s.valueFrom, s.value, s.valueTo))
    }
}
