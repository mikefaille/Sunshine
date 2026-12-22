import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'

import { mountAudioVideo } from './audioVideoMount.js'
import configDocumentation from '../../docs/configuration.md?raw'
import configurationShortcuts from '../../docs/configuration.js?raw'

beforeEach(() => {
  vi.stubGlobal('fetch', vi.fn().mockResolvedValue(Response.json({ status: true, sinks: {} })))
})

afterEach(() => {
  vi.unstubAllGlobals()
  vi.restoreAllMocks()
  document.body.innerHTML = ''
})

describe('keep default sink configuration', () => {
  it.each(['windows', 'linux', 'freebsd', 'macos'])('renders the shared checkbox on %s and preserves its saved value', async platform => {
    const { wrapper, config } = mountAudioVideo(platform)
    expect(wrapper.find('#keep_default_sink').exists()).toBe(true)
    expect(config.keep_default_sink).toBe('disabled')
    expect(wrapper.get('#keep_default_sink').element.checked).toBe(false)
    await wrapper.get('#keep_default_sink').setValue(true)
    expect(config.keep_default_sink).toBe('enabled')
    await wrapper.get('#keep_default_sink').setValue(false)
    expect(config.keep_default_sink).toBe('disabled')
    wrapper.unmount()
  })

  it('renders after the existing Windows audio controls and preserves its saved value', async () => {
    const { wrapper, config } = mountAudioVideo('windows', {}, {})
    expect(wrapper.findAll('select, input').map(field => field.attributes('id'))).toEqual([
      'audio_sink',
      'virtual_sink',
      'install_steam_audio_drivers',
      'stream_audio',
      'keep_default_sink',
    ])
    await wrapper.get('#install_steam_audio_drivers').setValue(false)
    await wrapper.get('#stream_audio').setValue(false)
    expect(config.install_steam_audio_drivers).toBe('disabled')
    expect(config.stream_audio).toBe('disabled')
    expect(config.keep_default_sink).toBe('disabled')
    await wrapper.get('#keep_default_sink').setValue(true)
    expect(config.keep_default_sink).toBe('enabled')
    await wrapper.get('#keep_default_sink').setValue(false)
    expect(config.keep_default_sink).toBe('disabled')
    wrapper.unmount()
  })

  it.each(['unknown', 'sunos', 'openbsd'])('hides the checkbox on unsupported platform %s', platform => {
    const { wrapper } = mountAudioVideo(platform)
    expect(wrapper.find('#keep_default_sink').exists()).toBe(false)
    wrapper.unmount()
  })

  it('rejects an empty platform string in AudioVideo', () => {
    expect(() => mountAudioVideo('')).toThrow(TypeError)
  })

  it('provides the standard documentation table and a working configuration shortcut', () => {
    const section = configDocumentation.split('### keep_default_sink\n')[1].split('\n### ')[0]
    // Doxygen emits configuration headings as h2 and gives tables this class.
    document.body.innerHTML = '<input id="host-authority" value="localhost:47990">'
      + '<h2>keep_default_sink</h2>' + section.replace('<table>', '<table class="doxtable">')
    const rows = [...document.querySelectorAll('tr')]
    expect(rows.map(row => row.cells[0].textContent.trim())).toEqual(['Description', 'Default', 'Example'])
    expect(rows[1].textContent).toContain('disabled')
    expect(rows[2].textContent).toContain('keep_default_sink = enabled')

    new Function('document', configurationShortcuts)(document)
    document.dispatchEvent(new Event('DOMContentLoaded'))
    const button = document.querySelector('.open-button')
    expect(button.textContent).toBe('Open configuration')
    const open = vi.spyOn(window, 'open').mockImplementation(() => null)
    button.click()
    expect(open).toHaveBeenCalledWith('https://localhost:47990/config/#keep_default_sink', '_blank', 'noopener')
  })
})
