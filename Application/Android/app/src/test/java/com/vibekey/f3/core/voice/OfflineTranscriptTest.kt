package com.vibekey.f3.core.voice

import org.junit.Assert.assertEquals
import org.junit.Test

class OfflineTranscriptTest {
    @Test
    fun extract_readsTextAndPartialFields() {
        assertEquals("今天 天气 怎么样", OfflineTranscript.extract("""{"text":"今天 天气 怎么样"}""", "text"))
        assertEquals("你好", OfflineTranscript.extract("""{"partial":"你好"}""", "partial"))
        assertEquals("", OfflineTranscript.extract("not json", "text"))
        assertEquals("", OfflineTranscript.extract("", "text"))
    }

    @Test
    fun clean_removesSpacesBetweenHanCharactersAndPunctuation() {
        assertEquals("今天天气怎么样", OfflineTranscript.clean("今天 天气 怎么样"))
        assertEquals("打开抖音", OfflineTranscript.clean("打开  抖音"))
        assertEquals("你好，世界", OfflineTranscript.clean("你好 ， 世界"))
    }

    @Test
    fun clean_keepsSpacesBetweenLatinWords() {
        assertEquals("hello world 你好世界", OfflineTranscript.clean("hello world 你好 世界"))
    }
}