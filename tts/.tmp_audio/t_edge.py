import asyncio, edge_tts, sys
async def main():
    c = edge_tts.Communicate("你好，这是一段中文语音测试。", "zh-CN-XiaoxiaoNeural")
    await c.save(r"~/smart-recorder/tts/.tmp_audio/t_zh.mp3")
asyncio.run(main())
