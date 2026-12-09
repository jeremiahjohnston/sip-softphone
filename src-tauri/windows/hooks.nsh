; Extra installer steps, run by Tauri's NSIS installer.
;
; Tauri registers tel:, sip:, sips: and callto: under Software\Classes, but
; Windows 10/11 only lets an app become the default for a link type through
; Settings > Apps > Default apps, and an app is only listed there when it
; declares its capabilities under RegisteredApplications. That's what this does.
; SHCTX is HKCU for a per-user install and HKLM for a per-machine one.

!define SP_CAPS "Software\dev.jeremiah.sipsoftphone\Capabilities"
!define SP_PROGID "SIPSoftphone.Link"

!macro NSIS_HOOK_POSTINSTALL
  WriteRegStr SHCTX "Software\Classes\${SP_PROGID}" "" "SIP Softphone call link"
  WriteRegStr SHCTX "Software\Classes\${SP_PROGID}" "URL Protocol" ""
  WriteRegStr SHCTX "Software\Classes\${SP_PROGID}\DefaultIcon" "" "$INSTDIR\${MAINBINARYNAME}.exe,0"
  WriteRegStr SHCTX "Software\Classes\${SP_PROGID}\shell\open\command" "" '"$INSTDIR\${MAINBINARYNAME}.exe" "%1"'

  WriteRegStr SHCTX "${SP_CAPS}" "ApplicationName" "SIP Softphone"
  WriteRegStr SHCTX "${SP_CAPS}" "ApplicationDescription" "Make calls from tel:, sip: and callto: links"
  WriteRegStr SHCTX "${SP_CAPS}" "ApplicationIcon" "$INSTDIR\${MAINBINARYNAME}.exe,0"
  WriteRegStr SHCTX "${SP_CAPS}\URLAssociations" "tel" "${SP_PROGID}"
  WriteRegStr SHCTX "${SP_CAPS}\URLAssociations" "sip" "${SP_PROGID}"
  WriteRegStr SHCTX "${SP_CAPS}\URLAssociations" "sips" "${SP_PROGID}"
  WriteRegStr SHCTX "${SP_CAPS}\URLAssociations" "callto" "${SP_PROGID}"
  WriteRegStr SHCTX "Software\RegisteredApplications" "SIP Softphone" "${SP_CAPS}"
!macroend

!macro NSIS_HOOK_POSTUNINSTALL
  DeleteRegValue SHCTX "Software\RegisteredApplications" "SIP Softphone"
  DeleteRegKey SHCTX "Software\dev.jeremiah.sipsoftphone"
  DeleteRegKey SHCTX "Software\Classes\${SP_PROGID}"
!macroend
