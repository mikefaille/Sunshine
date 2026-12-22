import { mount } from '@vue/test-utils'
import { ref } from 'vue'

import AudioVideo from '../../src_assets/common/assets/web/configs/tabs/AudioVideo.vue'
import configTabs from '../../src_assets/common/assets/web/configs/config_tabs.json'

/**
 * Mount the AudioVideo config tab with optional config overrides and component stubs.
 *
 * `AudioSinkSelector` is stubbed by default so tests that do not exercise sink
 * discovery avoid rendering or interacting with the selector internals. Callers
 * testing the real selector pass `{}` for `stubs`.
 *
 * @param {string} platform Platform name provided to the component.
 * @param {Object} [overrides] Option values merged into the default `av` tab config.
 * @param {Object} [stubs] Component stubs merged into the default stub map.
 * @return {{ wrapper: import('@vue/test-utils').VueWrapper, config: Object }} Mounted wrapper and mutable config.
 */
export function mountAudioVideo(platform, overrides = {}, stubs = { AudioSinkSelector: true }) {
  const config = structuredClone(configTabs.find(tab => tab.id === 'av').options)
  Object.assign(config, overrides)
  const wrapper = mount(AudioVideo, {
    props: { platform, config },
    global: {
      mocks: { $t: key => key },
      provide: {
        platform: ref(platform),
        i18n: { t: key => key },
      },
      stubs: {
        AdapterNameSelector: true,
        DisplayOutputSelector: true,
        DisplayDeviceOptions: true,
        DisplayModesSettings: true,
        ...stubs,
      },
    },
  })
  return { wrapper, config }
}
