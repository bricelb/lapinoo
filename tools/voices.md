# Voix de Lapinou (ElevenLabs)

La voix se choisit dans `relay/.env` avec `ELEVENLABS_VOICE_ID`. `python3 relay/setup_agent.py --list` affiche les voix de
ton compte et de la bibliothèque. Une voix sur mesure se crée dans ElevenLabs (Voice Design), puis son identifiant se
copie dans `.env`.

Pour changer la voix d'un agent existant sans tout recréer, envoie un PATCH sur
`/v1/convai/agents/<agent_id>` avec `conversation_config.tts.voice_id`, ou relance `setup_agent.py`.
