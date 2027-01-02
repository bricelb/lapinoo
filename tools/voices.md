# Lapinou's voice (ElevenLabs)

The voice is chosen in `relay/.env` with `ELEVENLABS_VOICE_ID`. `python3 relay/setup_agent.py --list` shows the
voices of your account and of the library. A custom voice is made in ElevenLabs (Voice Design), then its id is
copied into `.env`.

To change the voice of an existing agent without recreating everything, send a PATCH to
`/v1/convai/agents/<agent_id>` with `conversation_config.tts.voice_id`, or run `setup_agent.py` again.
