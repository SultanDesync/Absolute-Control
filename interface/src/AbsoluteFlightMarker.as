package
{
    import acp.ui.VectorTextRenderer;
    import flash.display.GradientType;
    import flash.display.MovieClip;
    import flash.display.Shape;
    import flash.display.Sprite;
    import flash.events.Event;
    import flash.geom.Matrix;

    // 6DoF Flight HUD: nose-relative TVI (green positive / red negative), G-force meter,
    // boost heat gauge, parking brake indicator, and G-LOC blackout / negative-G redout vignette.
    [SWF(width="1920", height="1080", frameRate="60", backgroundColor="#000000")]
    public class AbsoluteFlightMarker extends MovieClip
    {
        private static const SCREEN_W:Number = 1920;
        private static const SCREEN_H:Number = 1080;
        private static const CENTER_X:Number = 960;
        private static const CENTER_Y:Number = 540;
        private static const RADIUS:Number = 225;

        private static const LINE_COLOR:uint = 0xA0A0A8;
        private static const PROGRADE_COLOR:uint = 0x5CE896;
        private static const RETRO_COLOR:uint = 0xFF4B3A;
        private static const AMBER_COLOR:uint = 0xFFB040;
        private static const CYAN_COLOR:uint = 0x70C8F0;
        private static const TEXT_COLOR:uint = 0xF0F4F2;
        private static const DARK_PLATE:uint = 0x101820;

        private static const BOOST_X:Number = CENTER_X + 410;
        private static const BOOST_TOP:Number = CENTER_Y - 90;
        private static const BOOST_H:Number = 180;
        private static const BOOST_W:Number = 14;

        private static const G_X:Number = CENTER_X;
        private static const G_Y:Number = CENTER_Y + RADIUS + 46;
        private static const G_RING_R:Number = 26;

        public var BGSCodeObj:Object = {};

        private var vignetteShape:Shape = new Shape();
        private var blackoutText:Sprite = new Sprite();
        private var hudLayer:Sprite = new Sprite();

        private var progradeMark:Shape = new Shape();
        private var retrogradeMark:Shape = new Shape();

        private var modeLabel:Sprite = new Sprite();
        private var speedLabel:Sprite = new Sprite();
        private var fwdLabel:Sprite = new Sprite();
        private var brakeBanner:Sprite = new Sprite();
        private var brakeLabel:Sprite = new Sprite();

        private var boostHotBand:Shape = new Shape();
        private var boostRelightTick:Shape = new Shape();
        private var boostFill:Shape = new Shape();
        private var boostStateLabel:Sprite = new Sprite();

        private var gRing:Shape = new Shape();
        private var gDot:Shape = new Shape();
        private var gStrainBar:Shape = new Shape();
        private var gValueLabel:Sprite = new Sprite();

        private var lastModeKey:String = "";
        private var lastSpeedKey:String = "";
        private var lastFwdKey:String = "";
        private var lastBrakeKey:String = "";
        private var lastBoostKey:String = "";
        private var lastGKey:String = "";
        private var lastBlackoutKey:String = "";

        public function AbsoluteFlightMarker()
        {
            super();
            visible = false;
            mouseEnabled = false;
            mouseChildren = false;

            addChild(vignetteShape);
            addChild(blackoutText);
            addChild(hudLayer);

            drawPrograde(progradeMark);
            drawRetrograde(retrogradeMark);
            hudLayer.addChild(progradeMark);
            hudLayer.addChild(retrogradeMark);

            modeLabel.x = CENTER_X - 110;
            modeLabel.y = CENTER_Y - RADIUS - 26;
            hudLayer.addChild(modeLabel);

            speedLabel.x = CENTER_X - 95;
            speedLabel.y = CENTER_Y + RADIUS + 12;
            hudLayer.addChild(speedLabel);

            fwdLabel.x = CENTER_X + 18;
            fwdLabel.y = CENTER_Y + RADIUS + 12;
            hudLayer.addChild(fwdLabel);

            hudLayer.addChild(brakeBanner);
            brakeBanner.addChild(brakeLabel);

            // Boost heat gauge
            var boostTrack:Shape = new Shape();
            boostTrack.graphics.lineStyle(1, LINE_COLOR, 0.8);
            boostTrack.graphics.beginFill(DARK_PLATE, 0.65);
            boostTrack.graphics.drawRect(BOOST_X, BOOST_TOP, BOOST_W, BOOST_H);
            boostTrack.graphics.endFill();
            hudLayer.addChild(boostTrack);
            hudLayer.addChild(boostHotBand);
            hudLayer.addChild(boostRelightTick);
            hudLayer.addChild(boostFill);
            boostStateLabel.x = BOOST_X - 18;
            boostStateLabel.y = BOOST_TOP + BOOST_H + 8;
            hudLayer.addChild(boostStateLabel);

            // G-force meter
            hudLayer.addChild(gRing);
            hudLayer.addChild(gDot);
            hudLayer.addChild(gStrainBar);
            gValueLabel.x = G_X + G_RING_R + 12;
            gValueLabel.y = G_Y - 12;
            hudLayer.addChild(gValueLabel);

            addEventListener(Event.ENTER_FRAME, onEnterFrame);
        }

        public function onCodeObjCreate():void
        {
        }

        private function drawPrograde(mark:Shape):void
        {
            mark.graphics.lineStyle(2, PROGRADE_COLOR, 0.95);
            mark.graphics.drawCircle(0, 0, 9);
            mark.graphics.moveTo(-9, 0);
            mark.graphics.lineTo(-19, 0);
            mark.graphics.moveTo(9, 0);
            mark.graphics.lineTo(19, 0);
            mark.graphics.moveTo(0, -9);
            mark.graphics.lineTo(0, -18);
        }

        private function drawRetrograde(mark:Shape):void
        {
            mark.graphics.lineStyle(2, RETRO_COLOR, 0.95);
            mark.graphics.drawCircle(0, 0, 9);
            mark.graphics.moveTo(-9, 0);
            mark.graphics.lineTo(-19, 0);
            mark.graphics.moveTo(9, 0);
            mark.graphics.lineTo(19, 0);
            mark.graphics.moveTo(-6, -6);
            mark.graphics.lineTo(6, 6);
            mark.graphics.moveTo(-6, 6);
            mark.graphics.lineTo(6, -6);
        }

        private function updateText(target:Sprite, text:String, size:Number, color:uint, bold:Boolean, cache:String):String
        {
            var nextKey:String = text + "|" + String(color);
            if (nextKey == cache) return cache;
            VectorTextRenderer.drawText(target, text, size, color, bold);
            return nextKey;
        }

        private function renderVignette(tunnel:Number, fade:Number, red:Number, greyout:Number, blackout:Boolean,
            visLeft:Number, visTop:Number, visW:Number, visH:Number):void
        {
            vignetteShape.graphics.clear();
            var hasEffects:Boolean = tunnel > 0.002 || fade > 0.002 || red > 0.002 || greyout > 0.02 || blackout;
            if (!hasEffects) {
                blackoutText.visible = false;
                return;
            }

            var fillX:Number = visLeft - 64;
            var fillY:Number = visTop - 64;
            var fillW:Number = visW + 128;
            var fillH:Number = visH + 128;

            if (greyout > 0.02 && red < 0.25) {
                vignetteShape.graphics.beginFill(0x505458, Math.min(0.22, greyout * 0.22));
                vignetteShape.graphics.drawRect(fillX, fillY, fillW, fillH);
                vignetteShape.graphics.endFill();
            }

            if (tunnel > 0.002 || red > 0.002) {
                var outerColor:uint = red > 0.15 ? 0x8C0505 : 0x000000;
                var outerAlpha:Number = Math.min(0.96, Math.max(tunnel * 0.92, red * 0.78));
                var midAlpha:Number = outerAlpha * 0.45;
                var clearStop:Number = Math.max(40, Math.min(220, 220 - 155 * Math.max(tunnel, red * 0.7)));
                var mat:Matrix = new Matrix();
                mat.createGradientBox(visW, visH, 0, visLeft, visTop);
                vignetteShape.graphics.beginGradientFill(
                    GradientType.RADIAL,
                    [outerColor, outerColor, outerColor],
                    [0, midAlpha, outerAlpha],
                    [0, clearStop, 255],
                    mat
                );
                vignetteShape.graphics.drawRect(fillX, fillY, fillW, fillH);
                vignetteShape.graphics.endFill();
            }

            if (red > 0.01 && !blackout) {
                vignetteShape.graphics.beginFill(0x8C0505, Math.min(0.22, red * 0.18));
                vignetteShape.graphics.drawRect(fillX, fillY, fillW, fillH);
                vignetteShape.graphics.endFill();
            }

            if (fade > 0.002) {
                var lockColor:uint = red > 0.4 ? 0x6B0303 : 0x000000;
                vignetteShape.graphics.beginFill(lockColor, Math.min(1, fade));
                vignetteShape.graphics.drawRect(fillX, fillY, fillW, fillH);
                vignetteShape.graphics.endFill();
            }

            blackoutText.visible = blackout && fade > 0.35;
            if (blackoutText.visible) {
                var msg:String = red > 0.45 ? "NEGATIVE-G REDOUT" : "G-LOC";
                var col:uint = red > 0.45 ? RETRO_COLOR : TEXT_COLOR;
                blackoutText.x = CENTER_X - (red > 0.45 ? 92 : 34);
                blackoutText.y = CENTER_Y - 12;
                lastBlackoutKey = updateText(blackoutText, msg, 20, col, true, lastBlackoutKey);
            }
        }

        private function onEnterFrame(event:Event):void
        {
            if (BGSCodeObj == null || BGSCodeObj.alpha == null) return;

            var hudAlpha:Number = Math.max(0, Math.min(1, Number(BGSCodeObj.alpha())));
            var aspect:Number = BGSCodeObj.aspectRatio != null ? Number(BGSCodeObj.aspectRatio()) : (SCREEN_W / SCREEN_H);
            if (isNaN(aspect) || aspect < 1.0) aspect = SCREEN_W / SCREEN_H;
            var visW:Number = Math.max(SCREEN_W, SCREEN_H * aspect);
            var visH:Number = Math.max(SCREEN_H, SCREEN_W / aspect);
            var visLeft:Number = CENTER_X - visW * 0.5;
            var visTop:Number = CENTER_Y - visH * 0.5;

            var tunnel:Number = Math.max(0, Math.min(1, Number(BGSCodeObj.gTunnel())));
            var fade:Number = Math.max(0, Math.min(1, Number(BGSCodeObj.gFade())));
            var red:Number = Math.max(0, Math.min(1, Number(BGSCodeObj.gRed())));
            var greyout:Number = Math.max(0, Math.min(1, Number(BGSCodeObj.gGreyout())));
            var blackout:Boolean = Number(BGSCodeObj.gBlackout()) > 0.5;

            renderVignette(tunnel, fade, red, greyout, blackout, visLeft, visTop, visW, visH);

            hudLayer.alpha = hudAlpha;
            hudLayer.visible = hudAlpha > 0.01;
            visible = hudLayer.visible || tunnel > 0.002 || fade > 0.002 || red > 0.002 || blackout;
            if (!hudLayer.visible) return;

            // TVI: full-FOV projection clamped at screen edge (green positive, red retrograde).
            var mx:Number = Number(BGSCodeObj.markerX());
            var my:Number = Number(BGSCodeObj.markerY());
            var totalSpeed:Number = Math.max(0, Number(BGSCodeObj.speed()));
            var fwdSpeed:Number = Number(BGSCodeObj.forwardSpeed());
            var isNegative:Boolean = BGSCodeObj.markerRetrograde != null ?
                Number(BGSCodeObj.markerRetrograde()) > 0.5 : (fwdSpeed < -0.5);
            var isClamped:Boolean = BGSCodeObj.markerClamped != null && Number(BGSCodeObj.markerClamped()) > 0.5;
            var halfW:Number = Math.max(100, visW * 0.5 - 36);
            var halfH:Number = Math.max(100, visH * 0.5 - 36);
            progradeMark.visible = !isNegative;
            retrogradeMark.visible = isNegative;
            var tvi:Shape = isNegative ? retrogradeMark : progradeMark;
            tvi.alpha = totalSpeed < 0.75 ? 0.35 : (isClamped ? 0.65 : 1.0);
            tvi.x = CENTER_X + mx * halfW;
            tvi.y = CENTER_Y - my * halfH;

            // Mode badge
            var fmode:int = int(Math.round(Number(BGSCodeObj.flightMode())));
            var coupled:Boolean = Number(BGSCodeObj.coupled()) > 0.5;
            var modeText:String = coupled ? "COUPLED ASSIST" : (fmode == 2 ? "NEWTON 6DOF" : "DECOUPLED 6DOF");
            var modeCol:uint = coupled ? AMBER_COLOR : (fmode == 2 ? CYAN_COLOR : PROGRADE_COLOR);
            lastModeKey = updateText(modeLabel, modeText, 15, modeCol, true, lastModeKey);

            // Speed + signed forward TVI velocity
            var spdInt:int = int(Math.round(totalSpeed));
            var fwdInt:int = int(Math.round(fwdSpeed));
            lastSpeedKey = updateText(speedLabel, String(spdInt) + " M/S", 16, TEXT_COLOR, true, lastSpeedKey);
            var fwdStr:String = (fwdInt >= 0 ? "+" : "") + String(fwdInt) + " FWD";
            lastFwdKey = updateText(fwdLabel, fwdStr, 15, fwdInt < 0 ? RETRO_COLOR : PROGRADE_COLOR, true, lastFwdKey);

            // Parking brake banner
            var brakeState:int = int(Math.round(Number(BGSCodeObj.brakeState())));
            brakeBanner.visible = brakeState > 0;
            if (brakeBanner.visible) {
                var latched:Boolean = brakeState >= 2;
                var bCol:uint = latched ? RETRO_COLOR : AMBER_COLOR;
                var bMsg:String = latched ? "SPACE BRAKE LATCHED" : "SPACE BRAKE";
                brakeBanner.graphics.clear();
                brakeBanner.graphics.lineStyle(2, bCol, 0.9);
                brakeBanner.graphics.beginFill(DARK_PLATE, 0.8);
                var bw:Number = latched ? 224 : 148;
                brakeBanner.graphics.drawRect(CENTER_X - bw * 0.5, CENTER_Y - RADIUS - 58, bw, 24);
                brakeBanner.graphics.endFill();
                brakeLabel.x = CENTER_X - bw * 0.5 + 12;
                brakeLabel.y = CENTER_Y - RADIUS - 55;
                lastBrakeKey = updateText(brakeLabel, bMsg, 14, bCol, true, lastBrakeKey);
            }

            // Boost heat gauge
            var heat:Number = Math.max(0, Math.min(1, Number(BGSCodeObj.boostHeat())));
            var hotZone:Number = Math.max(0.1, Math.min(0.95, Number(BGSCodeObj.boostHotZone())));
            var relight:Number = Math.max(0, Math.min(0.95, Number(BGSCodeObj.boostRelight())));
            var bActive:Boolean = Number(BGSCodeObj.boostActive()) > 0.5;
            var bOver:Boolean = Number(BGSCodeObj.boostOverheated()) > 0.5;

            boostHotBand.graphics.clear();
            var hotH:Number = BOOST_H * (1 - hotZone);
            boostHotBand.graphics.beginFill(AMBER_COLOR, 0.25);
            boostHotBand.graphics.drawRect(BOOST_X + 1, BOOST_TOP + 1, BOOST_W - 2, hotH);
            boostHotBand.graphics.endFill();

            boostRelightTick.graphics.clear();
            var relY:Number = BOOST_TOP + BOOST_H * (1 - relight);
            boostRelightTick.graphics.lineStyle(1, TEXT_COLOR, 0.85);
            boostRelightTick.graphics.moveTo(BOOST_X - 3, relY);
            boostRelightTick.graphics.lineTo(BOOST_X + BOOST_W + 3, relY);

            boostFill.graphics.clear();
            if (heat > 0.005) {
                var fillCol:uint = bOver ? RETRO_COLOR : (heat >= hotZone ? AMBER_COLOR : (bActive ? CYAN_COLOR : TEXT_COLOR));
                var fh:Number = BOOST_H * heat;
                boostFill.graphics.beginFill(fillCol, 0.92);
                boostFill.graphics.drawRect(BOOST_X + 1, BOOST_TOP + BOOST_H - fh, BOOST_W - 2, fh);
                boostFill.graphics.endFill();
            }
            var boostTag:String = bOver ? "OVERHEAT" : (heat >= hotZone ? "HOT" : (bActive ? "BOOST" : "HEAT"));
            var boostCol:uint = bOver ? RETRO_COLOR : (heat >= hotZone ? AMBER_COLOR : TEXT_COLOR);
            lastBoostKey = updateText(boostStateLabel, boostTag, 12, boostCol, true, lastBoostKey);

            // G-force meter
            var gTot:Number = Number(BGSCodeObj.gTotal());
            var gVert:Number = Number(BGSCodeObj.gVertical());
            var gLoad:Number = Number(BGSCodeObj.gLoad());
            var gDx:Number = Number(BGSCodeObj.gDotX());
            var gDy:Number = Number(BGSCodeObj.gDotY());
            var gStrain:Number = Math.max(0, Math.min(1, Number(BGSCodeObj.gStrain())));
            var gCol:uint = gLoad >= 1.0 ? RETRO_COLOR : (gLoad >= 0.7 ? AMBER_COLOR : PROGRADE_COLOR);

            gRing.graphics.clear();
            gRing.graphics.lineStyle(1.5, gCol, 0.75);
            gRing.graphics.beginFill(DARK_PLATE, 0.45);
            gRing.graphics.drawCircle(G_X, G_Y, G_RING_R);
            gRing.graphics.endFill();
            gRing.graphics.lineStyle(1, LINE_COLOR, 0.35);
            gRing.graphics.moveTo(G_X - G_RING_R, G_Y);
            gRing.graphics.lineTo(G_X + G_RING_R, G_Y);
            gRing.graphics.moveTo(G_X, G_Y - G_RING_R);
            gRing.graphics.lineTo(G_X, G_Y + G_RING_R);

            gDot.graphics.clear();
            gDot.graphics.beginFill(gCol, 0.95);
            gDot.graphics.drawCircle(G_X + gDx * G_RING_R, G_Y + gDy * G_RING_R, 3.5);
            gDot.graphics.endFill();

            gStrainBar.graphics.clear();
            gStrainBar.graphics.beginFill(DARK_PLATE, 0.65);
            gStrainBar.graphics.drawRect(G_X - 45, G_Y + G_RING_R + 6, 90, 5);
            gStrainBar.graphics.endFill();
            if (gStrain > 0.005) {
                var sCol:uint = red > 0.25 ? RETRO_COLOR : (gStrain > 0.7 ? AMBER_COLOR : TEXT_COLOR);
                gStrainBar.graphics.beginFill(sCol, 0.95);
                gStrainBar.graphics.drawRect(G_X - 45, G_Y + G_RING_R + 6, 90 * gStrain, 5);
                gStrainBar.graphics.endFill();
            }

            var signedG:Number = gVert < -0.5 ? gVert : gTot;
            var gTenths:int = int(Math.round(signedG * 10));
            var gSign:String = gTenths < 0 ? "-" : "";
            var gAbs:int = gTenths < 0 ? -gTenths : gTenths;
            var gStr:String = gSign + String(int(gAbs / 10)) + "." + String(gAbs % 10) + " G";
            lastGKey = updateText(gValueLabel, gStr, 15, gVert < -0.5 && gLoad >= 0.7 ? RETRO_COLOR : gCol, true, lastGKey);
        }
    }
}
