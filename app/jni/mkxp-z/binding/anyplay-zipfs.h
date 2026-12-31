/*
** anyplay-zipfs.h
**
** AnyPlay: lets Ruby code see the files of a game that is played straight from a
** .zip. Included ONCE by binding-mri.cpp (so no build file has to change).
**
** The engine itself (Bitmap, Audio, load_data, Font, scripts) already reads through
** PhysFS, so it sees the zip. What it does NOT see is Ruby's own File / Dir (File.exist?,
** File.open("Data/x.txt"), Dir.glob("Graphics/*")): those hit the real disk, where only
** the save folder exists. This file adds
**   - System.zip_mode?                  true when a zip game is running
**   - System.zip_stat(path)             nil | 1 (file) | 2 (directory)
**   - System.zip_size(path)             file size or nil
**   - System.zip_children(dir)          names inside dir (Array) or nil
**   - System.zip_read(path)             whole file (binary String) or nil
** and a Ruby layer (ANYPLAY_ZIPFS_RB) that makes File / Dir / IO fall back to them when
** the real disk has no such path. Everything is a no-op for normal folder games.
*/

#ifndef ANYPLAY_ZIPFS_H
#define ANYPLAY_ZIPFS_H

RB_METHOD(zipfsMode) {
    RB_UNUSED_PARAM;
    return shState->fileSystem().zipMode() ? Qtrue : Qfalse;
}

RB_METHOD(zipfsStat) {
    RB_UNUSED_PARAM;
    VALUE path;
    rb_scan_args(argc, argv, "1", &path);
    SafeStringValue(path);
    int t = shState->fileSystem().virtualStat(RSTRING_PTR(path));
    return t == 0 ? Qnil : INT2FIX(t);
}

RB_METHOD(zipfsSize) {
    RB_UNUSED_PARAM;
    VALUE path;
    rb_scan_args(argc, argv, "1", &path);
    SafeStringValue(path);
    long long size = 0;
    int t = shState->fileSystem().virtualStat(RSTRING_PTR(path), &size);
    return t == 1 ? LL2NUM(size) : Qnil;
}

RB_METHOD(zipfsChildren) {
    RB_UNUSED_PARAM;
    VALUE dir;
    rb_scan_args(argc, argv, "1", &dir);
    SafeStringValue(dir);
    std::vector<std::string> names;
    if (!shState->fileSystem().virtualList(RSTRING_PTR(dir), names))
        return Qnil;
    VALUE ary = rb_ary_new();
    for (size_t i = 0; i < names.size(); ++i)
        rb_ary_push(ary, rb_utf8_str_new_cstr(names[i].c_str()));
    return ary;
}

RB_METHOD(zipfsRead) {
    RB_UNUSED_PARAM;
    VALUE path;
    rb_scan_args(argc, argv, "1", &path);
    SafeStringValue(path);
    std::string data;
    if (!shState->fileSystem().virtualRead(RSTRING_PTR(path), data))
        return Qnil;
    return rb_str_new(data.data(), data.size());
}

static void anyplayZipfsBind(VALUE mod) {
    _rb_define_module_function(mod, "zip_mode?", zipfsMode);
    _rb_define_module_function(mod, "zip_stat", zipfsStat);
    _rb_define_module_function(mod, "zip_size", zipfsSize);
    _rb_define_module_function(mod, "zip_children", zipfsChildren);
    _rb_define_module_function(mod, "zip_read", zipfsRead);
}

/* Ruby layer. Installed BEFORE the AnyPlayFastFiles wrappers (they capture
 * File.exist? etc. when they are defined), and only when System.zip_mode? is true. */
static const char *ANYPLAY_ZIPFS_RB = R"RB(
begin
if defined?(System) && System.respond_to?(:zip_mode?) && System.zip_mode?
  require 'stringio'
  module AnyPlayZipFS
    REAL_EXIST = File.method(:exist?)
    REAL_OPEN = File.method(:open)
    # time shown for files that exist only inside the zip: the zip's own mtime, the same for
    # every file (so "is PBS newer than Data?" checks never think something changed)
    MTIME = (File.mtime(ENV["ANYPLAY_GAME_ZIP"].to_s) rescue Time.at(0))
    # What File.open gives for a file inside the zip: a StringIO that also answers the
    # File-only methods games use (file.mtime, file.path, file.flock, ...)
    class ZipIO < StringIO
      attr_accessor :zip_path
      def path; @zip_path; end
      alias_method :to_path, :path
      def mtime; MTIME; end
      def ctime; MTIME; end
      def atime; MTIME; end
      def flock(*a); 0; end
      def fsync; 0; end
      def fdatasync; 0; end
      def chmod(*a); 0; end
      def inspect; "#<File:#{@zip_path}>"; end
      # games test "is this a File?" (is_a?(File), case/when File)
      def is_a?(k); (k == File || k == IO) ? true : super; end
      alias_method :kind_of?, :is_a?
      # Games add their own reading helpers to File (Essentials: fgetb / fgetw / fgetdw ...,
      # either in a module included into File or straight in class File). A StringIO has
      # none of them, so: 1) take over the modules File includes, 2) for methods written
      # straight into class File, run them on a real temporary copy of this file.
      def method_missing(name, *args, &blk)
        AnyPlayZipFS.adopt_modules
        return __send__(name, *args, &blk) if self.class.method_defined?(name)
        if File.method_defined?(name)
          real = real_file
          if real
            real.pos = pos
            begin
              return real.__send__(name, *args, &blk)
            ensure
              (self.pos = real.pos) rescue nil
            end
          end
        end
        super
      end
      def respond_to_missing?(name, priv = false)
        AnyPlayZipFS.adopt_modules
        self.class.method_defined?(name) || File.method_defined?(name) || super
      end
      def real_file
        return @real if @real
        dir = AnyPlayZipFS.tmp_dir or return nil
        @real_path = File.join(dir, "z#{$$}_#{object_id}.tmp")
        REAL_OPEN.call(@real_path, "wb") { |f| f.write(string) }
        @real = REAL_OPEN.call(@real_path, "rb")
      rescue Exception
        nil
      end
      def close
        r = super
        begin
          if @real
            @real.close unless @real.closed?
            File.delete(@real_path)
            @real = nil
          end
        rescue Exception
        end
        r
      end
    end
    SKIP_MODS = [Kernel, Comparable, Enumerable]
    # include into ZipIO every game-made module that class File includes
    def self.adopt_modules
      added = false
      File.ancestors.each do |m|
        next if m.is_a?(Class) || SKIP_MODS.include?(m) || ZipIO.include?(m) || IO.include?(m)
        begin
          ZipIO.send(:include, m)
          added = true
        rescue Exception
        end
      end
      added
    end
    # a writable folder for the temporary copies (only used for the rare class-File case)
    def self.tmp_dir
      return @tmp_dir if @tmp_dir
      [ENV["TMPDIR"], File.join(Dir.pwd, ".anyplay_tmp")].compact.each do |d|
        begin
          Dir.mkdir(d) unless REAL_EXIST.call(d)
          t = File.join(d, "t#{$$}.chk")
          REAL_OPEN.call(t, "wb") { |f| f.write("x") }
          File.delete(t)
          return @tmp_dir = d
        rescue Exception
        end
      end
      nil
    end
    # Creates a folder (and its parents) on the real disk, i.e. in the save folder.
    # Written by hand on purpose: the plugin ships no Ruby standard library, so
    # "require 'fileutils'" raises LoadError on the phone.
    REAL_MKDIR = Dir.method(:mkdir)
    def self.make_dirs(dir)
      cur = dir.start_with?("/") ? "/" : nil
      dir.split("/").each do |part|
        next if part.empty?
        cur = cur ? File.join(cur, part) : part
        begin
          REAL_MKDIR.call(cur) unless REAL_EXIST.call(cur)
        rescue Errno::EEXIST
        end
      end
    end
    # A write failed with ENOENT: if the parent folder of the path exists only inside
    # the zip, create it on the real disk and return true (the caller tries again).
    def self.make_parent_of(path)
      path = path.to_path if !path.is_a?(String) && path.respond_to?(:to_path)
      return false unless path.is_a?(String)
      dir = File.dirname(path.tr("\\", "/"))
      return false if dir == "." || stat(dir) != 2
      make_dirs(dir)
      true
    end
    # game-relative clean path, or nil when the path is not a plain relative game path
    def self.rel(p)
      p = p.to_path if !p.is_a?(String) && p.respond_to?(:to_path)
      return nil unless p.is_a?(String)
      return nil if p.empty? || p.bytesize > 500
      return nil if p.start_with?("/") || p =~ /\A[A-Za-z]:/
      parts = []
      p.tr("\\", "/").split("/").each do |x|
        next if x.empty? || x == "."
        if x == ".."
          return nil if parts.empty?
          parts.pop
        else
          parts << x
        end
      end
      parts.empty? ? nil : parts.join("/")
    end
    def self.stat(p)
      r = rel(p)
      r ? System.zip_stat(r) : nil
    end
    # a path that is only in the zip (not on the real disk)
    def self.only_zip_file(p)
      r = rel(p)
      return nil unless r
      return nil if REAL_EXIST.call(p)
      System.zip_stat(r) == 1 ? r : nil
    end
    # Script-folder games (LonaRPG): .json / .txt read as text lose the CR of CR LF,
    # as on Windows. Folder games get this from AnyPlayTextCR, which cannot reach
    # files that are read out of the zip.
    def self.text_crlf!(data, r, mode)
      return data unless r =~ /\.(?:json|txt)\z/i
      return data unless mode.nil? || (mode.is_a?(String) && mode =~ /\Art?(?::|\z)/)
      @script_game = System.zip_stat("Data/Scripts/102_ScriptImport.rb") == 1 if @script_game.nil?
      return data unless @script_game
      cr = "\r\n".dup.force_encoding(data.encoding)
      data.force_encoding(Encoding::BINARY).gsub!(cr.b, "\n".b)
      data.force_encoding(cr.encoding)
    end
    def self.io_for(r, mode, path = nil)
      data = System.zip_read(r) or return nil
      data = data.dup
      data.force_encoding(mode.to_s.include?("b") ? Encoding::BINARY : Encoding::UTF_8)
      data = text_crlf!(data, r, mode)
      io = ZipIO.new(data)
      io.zip_path = (path.is_a?(String) ? path : r)
      io
    end
    def self.read_mode?(m)
      return true if m.nil?
      return !(m & (File::WRONLY | File::RDWR | File::APPEND | File::CREAT | File::TRUNC) != 0) if m.is_a?(Integer)
      !(m.to_s =~ /[wa+]/)
    end
    def self.children(dir)
      r = dir.to_s.empty? || dir.to_s == "." ? "" : rel(dir)
      return nil if r.nil?
      System.zip_children(r)
    end
    # A zip hands out names in the order they were packed, a Windows folder by name.
    # Games that load every script of a folder (LonaRPG) depend on that order.
    def self.by_name(names)
      names.sort_by { |n| [n.b.upcase, n.b] }
    end
    # Dir.glob over the zip (names compared case-insensitively, like Windows)
    MAGIC = /[*?\[{]/
    def self.walk(base, segs, flags, out, depth = 0)
      return if segs.empty? || depth > 30
      seg = segs[0]
      rest = segs[1..-1]
      if seg == "**"
        walk(base, rest, flags, out, depth + 1) unless rest.empty?
        (children(base) || []).sort.each do |n|
          path = base.empty? ? n : "#{base}/#{n}"
          walk(path, segs, flags, out, depth + 1) if System.zip_stat(path) == 2
        end
      elsif seg !~ MAGIC
        (children(base) || []).sort.each do |n|
          next unless n.casecmp(seg) == 0
          path = base.empty? ? n : "#{base}/#{n}"
          if rest.empty?
            out << path
          elsif System.zip_stat(path) == 2
            walk(path, rest, flags, out, depth + 1)
          end
        end
      else
        (children(base) || []).sort.each do |n|
          next unless File.fnmatch(seg, n, File::FNM_EXTGLOB | File::FNM_CASEFOLD | (flags & File::FNM_DOTMATCH))
          path = base.empty? ? n : "#{base}/#{n}"
          if rest.empty?
            out << path
          elsif System.zip_stat(path) == 2
            walk(path, rest, flags, out, depth + 1)
          end
        end
      end
    end
    def self.glob(pattern, flags)
      r = rel(pattern.to_s.sub(/\/+\z/, ""))
      return [] unless r
      out = []
      walk("", r.split("/"), flags, out)
      out
    end
  end

  class << File
    [:exist?, :file?, :directory?].each do |meth|
      real = File.method(meth)
      want = meth == :exist? ? nil : (meth == :file? ? 1 : 2)
      define_method(meth) do |path|
        return true if real.call(path)
        t = AnyPlayZipFS.stat(path)
        t && (want.nil? || t == want) ? true : false
      end
    end
    alias_method :exists?, :exist?

    real_size = File.method(:size)
    define_method(:size) do |path|
      begin
        real_size.call(path)
      rescue Errno::ENOENT
        r = AnyPlayZipFS.rel(path)
        s = r && System.zip_size(r)
        raise unless s
        s
      end
    end

    real_open = File.method(:open)
    open_zip = lambda do |a, kw, blk|
      path = a[0]
      mode = a[1]
      mode = kw[:mode] if mode.nil?
      if AnyPlayZipFS.read_mode?(mode)
        r = AnyPlayZipFS.only_zip_file(path)
        if r
          io = AnyPlayZipFS.io_for(r, mode, path)
          if io
            return io unless blk
            begin
              return blk.call(io)
            ensure
              io.close unless io.closed?
            end
          end
        end
      else
        # writing into a folder that exists only inside the zip: create it on the real disk
        begin
          return kw.empty? ? real_open.call(*a, &blk) : real_open.call(*a, **kw, &blk)
        rescue Errno::ENOENT
          raise unless AnyPlayZipFS.make_parent_of(path)
          return kw.empty? ? real_open.call(*a, &blk) : real_open.call(*a, **kw, &blk)
        end
      end
      kw.empty? ? real_open.call(*a, &blk) : real_open.call(*a, **kw, &blk)
    end
    define_method(:open) { |*a, **kw, &b| open_zip.call(a, kw, b) }
    define_method(:new) { |*a, **kw, &b| open_zip.call(a, kw, b) }
  end

  begin
  # ---- more File predicates / Kernel#open / FileTest (they used to see only the real disk) ----
  class << File
    [:zero?, :empty?].each do |meth|
      next unless File.respond_to?(meth)
      real = File.method(meth)
      define_method(meth) do |path|
        return true if real.call(path)
        r = AnyPlayZipFS.only_zip_file(path)
        r ? System.zip_size(r) == 0 : false
      end
    end

    if File.respond_to?(:size?)
      real_size_p = File.method(:size?)
      define_method(:size?) do |path|
        v = real_size_p.call(path)
        return v if v
        r = AnyPlayZipFS.only_zip_file(path)
        s = r && System.zip_size(r)
        s && s > 0 ? s : nil
      end
    end

    [:readable?, :readable_real?].each do |meth|
      next unless File.respond_to?(meth)
      real = File.method(meth)
      define_method(meth) { |path| real.call(path) || !AnyPlayZipFS.stat(path).nil? }
    end

    [:mtime, :ctime, :atime].each do |meth|
      real = File.method(meth)
      define_method(meth) do |path|
        begin
          real.call(path)
        rescue Errno::ENOENT
          raise unless AnyPlayZipFS.stat(path)
          AnyPlayZipFS::MTIME
        end
      end
    end
  end

  # FileTest.exist? / file? / directory? are separate methods from File.exist? etc.
  # Essentials (safeExists?, pbRgssExists?, ...) calls FileTest.* a lot.
  [:exist?, :exists?, :file?, :directory?, :zero?, :empty?, :size?, :size, :readable?].each do |meth|
    next unless FileTest.respond_to?(meth) && File.respond_to?(meth)
    FileTest.define_singleton_method(meth) { |path| File.__send__(meth, path) }
  end

  # Kernel#open("Data/x.txt") of a file that exists only in the zip
  module Kernel
    alias_method :__anyplay_zip_open, :open
    def open(path, *a, **kw, &b)
      if (path.is_a?(String) || path.respond_to?(:to_path)) && AnyPlayZipFS.only_zip_file(path)
        return File.open(path, *a, **kw, &b)
      end
      __anyplay_zip_open(path, *a, **kw, &b)
    end
    private :open
  end
  rescue Exception => e
    (System.puts("AnyPlay zip shim extras failed: #{e.class}: #{e.message}") rescue nil)
  end

  class << IO
    # File === x / IO === x is also true for a file opened from the zip
    def ===(o)
      return true if (equal?(File) || equal?(IO)) && o.instance_of?(AnyPlayZipFS::ZipIO)
      super
    end
  end

  class << IO
    [:read, :binread, :readlines, :foreach].each do |meth|
      real = IO.method(meth)
      define_method(meth) do |*a, **kw, &b|
        r = a[0].is_a?(String) || a[0].respond_to?(:to_path) ? AnyPlayZipFS.only_zip_file(a[0]) : nil
        if r
          data = System.zip_read(r)
          if data
            data = data.dup
            data.force_encoding(meth == :binread ? Encoding::BINARY : Encoding::UTF_8)
            plain = meth != :binread && (kw.keys & [:mode, :binmode, :universal_newline, :newline, :flags]) - [:universal_newline] == []
            # read(path, length, offset) asks for raw bytes: leave those alone
            data = AnyPlayZipFS.text_crlf!(data, r, nil) if plain && !(meth == :read && a.size > 1)
            case meth
            when :read, :binread
              len = a[1]
              off = a[2] || 0
              data = data.byteslice(off, len || data.bytesize) || "" if len || off != 0
              return data
            when :readlines
              return StringIO.new(data).readlines(*a[1..-1])
            when :foreach
              return StringIO.new(data).each_line(*a[1..-1], &b) if b
              return StringIO.new(data).each_line(*a[1..-1])
            end
          end
        end
        kw.empty? ? real.call(*a, &b) : real.call(*a, **kw, &b)
      end
    end
  end

  # File.write / File.binwrite / Dir.mkdir inside a folder that exists only in the zip
  class << IO
    [:write, :binwrite].each do |meth|
      real = IO.method(meth)
      define_method(meth) do |*a, **kw, &b|
        begin
          kw.empty? ? real.call(*a, &b) : real.call(*a, **kw, &b)
        rescue Errno::ENOENT
          raise unless AnyPlayZipFS.make_parent_of(a[0])
          kw.empty? ? real.call(*a, &b) : real.call(*a, **kw, &b)
        end
      end
    end
  end

  class << Dir
    define_method(:mkdir) do |path, *rest|
      begin
        AnyPlayZipFS::REAL_MKDIR.call(path, *rest)
      rescue Errno::ENOENT
        raise unless AnyPlayZipFS.make_parent_of(path)
        AnyPlayZipFS::REAL_MKDIR.call(path, *rest)
      end
    end

    real_exist = Dir.method(:exist?)
    define_method(:exist?) { |path| real_exist.call(path) || AnyPlayZipFS.stat(path) == 2 }
    alias_method :exists?, :exist?

    real_children = Dir.method(:children)
    define_method(:children) do |dir, *rest|
      real = (real_children.call(dir, *rest) rescue nil)
      zip = AnyPlayZipFS.children(dir)
      raise Errno::ENOENT, dir.to_s if real.nil? && zip.nil?
      AnyPlayZipFS.by_name(((real || []) + (zip || [])).uniq)
    end
    define_method(:entries) { |dir, *rest| [".", ".."] + children(dir) }
    define_method(:each_child) do |dir, *rest, &b|
      list = children(dir)
      return list.each unless b
      list.each(&b)
      nil
    end
    define_method(:foreach) do |dir, *rest, &b|
      list = entries(dir)
      return list.each unless b
      list.each(&b)
      nil
    end

    real_glob = Dir.method(:glob)
    define_method(:glob) do |pattern, flags = 0, **kw, &b|
      pats = pattern.is_a?(Array) ? pattern : [pattern]
      res = []
      pats.each do |pt|
        disk = kw.empty? ? real_glob.call(pt, flags) : real_glob.call(pt, flags, **kw)
        zipped = kw[:base] ? [] : AnyPlayZipFS.glob(pt, flags)
        found = disk | zipped
        found.sort! unless disk.empty? || zipped.empty?
        res.concat(found)
      end
      res.uniq!
      return res unless b
      res.each(&b)
      nil
    end
    define_method(:[]) { |*pats, **kw| glob(pats.flatten, 0, **kw) }
  end
end
rescue Exception => e
  (System.puts("AnyPlay zip shim failed: #{e.class}: #{e.message}") rescue nil)
end
)RB";

#endif // ANYPLAY_ZIPFS_H
